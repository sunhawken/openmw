#include "riggeometry.hpp"

#include <algorithm>
#include <chrono>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string_view>
#include <unordered_map>

#include <osg/MatrixTransform>
#include <osg/TriangleIndexFunctor>

#include <osgUtil/CullVisitor>

#include <components/debug/debuglog.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/settings/values.hpp>
#include <osg/BoundingBox>

#include "skeleton.hpp"
#include "util.hpp"

namespace SceneUtil
{

    RigGeometry::RigGeometry()
    {
        setNumChildrenRequiringUpdateTraversal(1);
        // update done in accept(NodeVisitor&)
//## VR_PATCH BEGIN
// VR-TODO: What was the motivation for this?
        //setCullingActive(false);
//## VR_PATCH END
    }

    RigGeometry::RigGeometry(const RigGeometry& copy, const osg::CopyOp& copyop)
        : Drawable(copy, copyop)
        , mData(copy.mData)
    {
        setSourceGeometry(copy.mSourceGeometry);
        setNumChildrenRequiringUpdateTraversal(1);
    }

    void RigGeometry::setSourceGeometry(osg::ref_ptr<osg::Geometry> sourceGeometry)
    {
        if (mSurfaceDecals && mSourceGeometry != sourceGeometry)
            mSurfaceDecals->clear();
        for (unsigned int i = 0; i < 2; ++i)
            mGeometry[i] = nullptr;

        mSourceGeometry = sourceGeometry;

        for (unsigned int i = 0; i < 2; ++i)
        {
            const osg::Geometry& from = *sourceGeometry;

            // DO NOT COPY AND PASTE THIS CODE. Cloning osg::Geometry without also cloning its contained Arrays is
            // generally unsafe. In this specific case the operation is safe under the following two assumptions:
            // - When Arrays are removed or replaced in the cloned geometry, the original Arrays in their place must
            // outlive the cloned geometry regardless. (ensured by mSourceGeometry)
            // - Arrays that we add or replace in the cloned geometry must be explicitely forbidden from reusing
            // BufferObjects of the original geometry. (ensured by vbo below)
            mGeometry[i] = new osg::Geometry(from, osg::CopyOp::SHALLOW_COPY);
            mGeometry[i]->getOrCreateUserDataContainer()->addUserObject(new Resource::TemplateRef(mSourceGeometry));

            osg::Geometry& to = *mGeometry[i];
            to.setSupportsDisplayList(false);
            to.setUseVertexBufferObjects(true);
            to.setCullingActive(false); // make sure to disable culling since that's handled by this class
            to.setComputeBoundingBoxCallback(new CopyBoundingBoxCallback());
            to.setComputeBoundingSphereCallback(new CopyBoundingSphereCallback());

            // vertices and normals are modified every frame, so we need to deep copy them.
            // assign a dedicated VBO to make sure that modifications don't interfere with source geometry's VBO.
            osg::ref_ptr<osg::VertexBufferObject> vbo(new osg::VertexBufferObject);
            vbo->setUsage(GL_DYNAMIC_DRAW_ARB);

            osg::ref_ptr<osg::Array> vertexArray
                = static_cast<osg::Array*>(from.getVertexArray()->clone(osg::CopyOp::DEEP_COPY_ALL));
            if (vertexArray)
            {
                vertexArray->setVertexBufferObject(vbo);
                to.setVertexArray(vertexArray);
            }

            if (const osg::Array* normals = from.getNormalArray())
            {
                osg::ref_ptr<osg::Array> normalArray
                    = static_cast<osg::Array*>(normals->clone(osg::CopyOp::DEEP_COPY_ALL));
                if (normalArray)
                {
                    normalArray->setVertexBufferObject(vbo);
                    to.setNormalArray(normalArray, osg::Array::BIND_PER_VERTEX);
                }
            }

            if (const osg::Vec4Array* tangents = dynamic_cast<const osg::Vec4Array*>(from.getTexCoordArray(7)))
            {
                mSourceTangents = tangents;
                osg::ref_ptr<osg::Array> tangentArray
                    = static_cast<osg::Array*>(tangents->clone(osg::CopyOp::DEEP_COPY_ALL));
                tangentArray->setVertexBufferObject(vbo);
                to.setTexCoordArray(7, tangentArray, osg::Array::BIND_PER_VERTEX);
            }
            else
                mSourceTangents = nullptr;
        }
    }

    osg::ref_ptr<osg::Geometry> RigGeometry::getSourceGeometry() const
    {
        return mSourceGeometry;
    }

    std::vector<std::string> RigGeometry::getInfluenceBoneNames() const
    {
        std::vector<std::string> names;
        if (mData)
        {
            names.reserve(mData->mBones.size());
            for (const BoneInfo& info : mData->mBones)
                names.push_back(info.mName);
        }
        return names;
    }

    std::vector<RigGeometry::BoneInfo> RigGeometry::getBoneInfoList() const
    {
        if (mData)
            return mData->mBones;
        return {};
    }

    std::vector<RigGeometry::BoneWeights> RigGeometry::getPerVertexInfluences(std::size_t vertexCount) const
    {
        std::vector<BoneWeights> perVertex(vertexCount);
        if (mData)
        {
            for (const auto& influence : mData->mInfluences)
            {
                for (unsigned short vertex : influence.second)
                {
                    if (vertex < vertexCount)
                        perVertex[vertex] = influence.first;
                }
            }
        }
        return perVertex;
    }

    void RigGeometry::reinitialize()
    {
        mSkeleton = nullptr;
        mNodes.clear();
        mSkinToSkelMatrix = nullptr;
        mLastFrameNumber = 0;
        mBoundsFirstFrame = true;
    }

    void RigGeometry::applyJiggleSeamFeather(float distance)
    {
        if (distance <= 0.f || !mData || !mSourceGeometry)
            return;

        static const std::array<std::string_view, 4> jiggleBones
            = { "bip01 l breast", "bip01 r breast", "bip01 l butt", "bip01 r butt" };

        std::vector<bool> isJiggle(mData->mBones.size(), false);
        bool anyJiggle = false;
        for (std::size_t b = 0; b < mData->mBones.size(); ++b)
        {
            for (std::string_view name : jiggleBones)
            {
                if (mData->mBones[b].mName == name)
                {
                    isJiggle[b] = true;
                    anyJiggle = true;
                    break;
                }
            }
        }
        if (!anyJiggle)
            return;

        const osg::Vec3Array* verts = dynamic_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        if (!verts || verts->empty())
            return;
        const std::size_t nv = verts->size();

        // Open-edge (seam) boundary vertices: edges used by exactly one triangle.
        struct EdgeCounter
        {
            std::unordered_map<std::uint64_t, int>* edges = nullptr;
            void add(unsigned a, unsigned b)
            {
                if (a > b)
                    std::swap(a, b);
                (*edges)[(static_cast<std::uint64_t>(a) << 32) | b]++;
            }
            void operator()(unsigned i1, unsigned i2, unsigned i3)
            {
                add(i1, i2);
                add(i2, i3);
                add(i3, i1);
            }
        };
        std::unordered_map<std::uint64_t, int> edges;
        osg::TriangleIndexFunctor<EdgeCounter> collect;
        collect.edges = &edges;
        mSourceGeometry->accept(collect);

        std::vector<osg::Vec3f> boundary;
        for (const auto& [key, count] : edges)
        {
            if (count != 1)
                continue;
            const unsigned a = static_cast<unsigned>(key >> 32);
            const unsigned b = static_cast<unsigned>(key & 0xffffffffu);
            if (a < nv)
                boundary.push_back((*verts)[a]);
            if (b < nv)
                boundary.push_back((*verts)[b]);
        }
        if (boundary.empty())
            return;

        // Expand the grouped influence data to per-vertex, feather jiggle weights, renormalize.
        std::vector<BoneWeights> perVertex(nv);
        for (const auto& influence : mData->mInfluences)
            for (unsigned short v : influence.second)
                if (v < nv)
                    perVertex[v] = influence.first;

        const float invDist = 1.f / distance;
        for (std::size_t v = 0; v < nv; ++v)
        {
            float best = std::numeric_limits<float>::max();
            const osg::Vec3f& p = (*verts)[v];
            for (const osg::Vec3f& bp : boundary)
            {
                const float d2 = (p - bp).length2();
                if (d2 < best)
                    best = d2;
            }
            const float factor = std::min(1.f, std::sqrt(best) * invDist);
            if (factor >= 0.999f)
                continue;

            BoneWeights& weights = perVertex[v];
            float jiggleTotal = 0.f;
            float nonJiggleTotal = 0.f;
            for (auto& [bone, weight] : weights)
            {
                if (bone < isJiggle.size() && isJiggle[bone])
                    weight *= factor;
                if (bone < isJiggle.size() && isJiggle[bone])
                    jiggleTotal += weight;
                else
                    nonJiggleTotal += weight;
            }
            const float remaining = std::max(0.f, 1.f - jiggleTotal);
            if (nonJiggleTotal > 1e-6f)
            {
                const float s = remaining / nonJiggleTotal;
                for (auto& [bone, weight] : weights)
                    if (!(bone < isJiggle.size() && isJiggle[bone]))
                        weight *= s;
            }
            else if (jiggleTotal > 1e-6f)
            {
                const float s = 1.f / jiggleTotal;
                for (auto& [bone, weight] : weights)
                    weight *= s;
            }
            weights.erase(std::remove_if(weights.begin(), weights.end(),
                              [](const BoneWeight& bw) { return bw.second < 1e-5f; }),
                weights.end());
        }

        setInfluences(perVertex);
    }

    SurfaceDecals* RigGeometry::getOrCreateSurfaceDecals()
    {
        if (!mSurfaceDecals)
            mSurfaceDecals = new SurfaceDecals;
        return mSurfaceDecals.get();
    }

    osg::ref_ptr<osg::Geometry> RigGeometry::snapshotWorldGeometry(const osg::NodePath& path,
        const std::function<std::optional<osg::Matrixf>(std::string_view)>& boneWorld, bool positionsOnly,
        bool dynamicArraysOnly, const std::optional<osg::Vec3d>& referenceOrigin)
    {
        if (!mData || !mSourceGeometry) return {};
        auto skel = std::find_if(path.begin(), path.end(), [](osg::Node* n) {
            return dynamic_cast<Skeleton*>(n) != nullptr;
        });
        if (skel == path.end()) return {};
        // The same compensation as cull(), calculated locally so preparation cannot mutate rendering state.
        auto skinRoot = path.end();
        if (!mData->mRootBone.empty())
            skinRoot = std::find_if(skel + 1, path.end(), [&](osg::Node* n) {
                return Misc::StringUtils::ciEqual(n->getName(), mData->mRootBone);
            });
        if (skinRoot == path.end())
        {
            skinRoot = path.end() - 2;
            if ((*skinRoot)->getName() != getName()) ++skinRoot;
        }
        else ++skinRoot;
        osg::Matrix compensation;
        for (auto it = skel + 1; it != skinRoot; ++it)
            if (const auto* transform = (*it)->asTransform())
                transform->computeWorldToLocalMatrix(compensation, nullptr);
        osg::Matrixf skeletonInverse, drawableWorld;
        if (referenceOrigin)
        {
            auto skeletonWorld = osg::computeLocalToWorld(osg::NodePath(path.begin(), skel + 1));
            auto localDrawableWorld = osg::computeLocalToWorld(path);
            skeletonWorld.setTrans(skeletonWorld.getTrans() - *referenceOrigin);
            localDrawableWorld.setTrans(localDrawableWorld.getTrans() - *referenceOrigin);
            skeletonInverse = osg::Matrixf::inverse(skeletonWorld);
            drawableWorld = localDrawableWorld;
        }
        else
        {
            // Head and bisection snapshots evaluate the full skeleton path.
            skeletonInverse = osg::Matrixf::inverse(
                osg::computeLocalToWorld(osg::NodePath(path.begin(), skel + 1)));
            drawableWorld = osg::computeLocalToWorld(path);
        }
        const osg::Matrixf suffix = osg::Matrixf(compensation) * mData->mTransform * drawableWorld;
        std::vector<osg::Matrixf> matrices;
        for (const auto& info : mData->mBones)
        {
            auto world = boneWorld(info.mName);
            if (!world) return {};
            matrices.push_back(info.mInvBindMatrix * *world * skeletonInverse);
        }
        osg::ref_ptr<osg::Geometry> out;
        if (positionsOnly || dynamicArraysOnly)
        {
            const auto* source = dynamic_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
            if (!source) return {};
            out = new osg::Geometry;
            out->setVertexArray(new osg::Vec3Array(*source));
            if (dynamicArraysOnly && !positionsOnly)
            {
                // Actor-owned transient skinning output. Do not clone materials,
                // textures, topology, or cached model state on every frame.
                if (const auto* normals = dynamic_cast<const osg::Vec3Array*>(mSourceGeometry->getNormalArray()))
                    out->setNormalArray(new osg::Vec3Array(*normals), static_cast<osg::Array::Binding>(normals->getBinding()));
                if (const auto* tangents = dynamic_cast<const osg::Vec4Array*>(mSourceGeometry->getTexCoordArray(7)))
                    out->setTexCoordArray(7, new osg::Vec4Array(*tangents));
            }
        }
        else
            out = new osg::Geometry(*mSourceGeometry, osg::CopyOp::DEEP_COPY_ALL);
        auto* positions = dynamic_cast<osg::Vec3Array*>(out->getVertexArray());
        auto* normals = dynamic_cast<osg::Vec3Array*>(out->getNormalArray());
        if (!positions) return {};
        const auto* sourcePositions=static_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        const auto* sourceNormals=dynamic_cast<const osg::Vec3Array*>(mSourceGeometry->getNormalArray());
        const auto* sourceTangents=dynamic_cast<const osg::Vec4Array*>(mSourceGeometry->getTexCoordArray(7));
        auto* tangents=dynamic_cast<osg::Vec4Array*>(out->getTexCoordArray(7));
        // Match cull's unchanged bind-space fallback for vertices with no influences.
        for(auto& p:*positions) p=p*drawableWorld;
        if(normals)for(auto& n:*normals)n=osg::Matrixf::transform3x3(n,drawableWorld);
        if(tangents)for(auto& t:*tangents)t=osg::Vec4f(osg::Matrixf::transform3x3(osg::Vec3f(t.x(),t.y(),t.z()),drawableWorld),t.w());
        for (const auto& [influences, vertices] : mData->mInfluences)
        {
            osg::Matrixf matrix(0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,1);
            for (const auto& [index, weight] : influences)
                for (int i=0; i<16; ++i)
                    if (i%4 != 3) matrix.ptr()[i] += matrices[index].ptr()[i] * weight;
            matrix *= suffix;
            for (auto vertex : vertices)
            {
                (*positions)[vertex] = (*sourcePositions)[vertex] * matrix;
                if (normals && normals->size() == positions->size())
                    (*normals)[vertex] = osg::Matrixf::transform3x3((*sourceNormals)[vertex], matrix);
                if(tangents && tangents->size()==positions->size())
                {
                    const auto& t=(*sourceTangents)[vertex];
                    (*tangents)[vertex]=osg::Vec4f(osg::Matrixf::transform3x3(osg::Vec3f(t.x(),t.y(),t.z()),matrix),t.w());
                }
            }
        }
        return out;
    }

    void RigGeometry::setBonePoseOverrides(BonePoseOverrides overrides)
    {
        mBonePoseOverrides=std::move(overrides);
        mSkeleton=nullptr;mNodes.clear();mBoundsFirstFrame=true;mLastFrameNumber=~0u;
    }

    void RigGeometry::clearBonePoseOverrides()
    {
        if(mBonePoseOverrides.empty())return;
        mBonePoseOverrides.clear();
        mSkeleton=nullptr;mNodes.clear();mBoundsFirstFrame=true;mLastFrameNumber=~0u;
    }

    std::vector<std::string> RigGeometry::getInfluencingBoneNames() const
    {
        std::vector<std::string> result;
        if(mData)for(const auto& bone:mData->mBones)result.push_back(bone.mName);
        return result;
    }

    std::vector<unsigned short> RigGeometry::getVerticesInfluencedBy(std::string_view name) const
    {
        std::vector<unsigned short> result;
        if(!mData)return result;
        for(const auto& [influences,vertices]:mData->mInfluences)
            for(const auto& [index,weight]:influences)
                if(weight>0.f && Misc::StringUtils::ciEqual(mData->mBones[index].mName,name))
                {result.insert(result.end(),vertices.begin(),vertices.end());break;}
        return result;
    }

    std::optional<float> RigGeometry::getBoneLocalMaxX(std::string_view name) const
    {
        if (!mData || !mSourceGeometry)
            return {};
        const auto* vertices = dynamic_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        if (!vertices)
            return {};
        std::optional<float> result;
        for (const auto& [influences, indices] : mData->mInfluences)
            for (const auto& [bone, weight] : influences)
            {
                const auto& info = mData->mBones[bone];
                if (weight <= .5f || !Misc::StringUtils::ciEqual(info.mName, name))
                    continue;
                for (const auto index : indices)
                    if (index < vertices->size())
                    {
                        const float x = ((*vertices)[index] * info.mInvBindMatrix).x();
                        if (std::isfinite(x) && (!result || x > *result))
                            result = x;
                    }
            }
        return result;
    }

    void RigGeometry::slimAroundBones(const std::map<std::string, float, std::less<>>& factors)
    {
        if (!mData || !mSourceGeometry)
            return;
        const auto* source = dynamic_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        if (!source)
            return;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array(*source, osg::CopyOp::DEEP_COPY_ALL);
        bool changed = false;
        for (const auto& [influences, list] : mData->mInfluences)
        {
            for (const unsigned short index : list)
            {
                if (index >= source->size())
                    continue;
                const osg::Vec3f original = (*source)[index];
                osg::Vec3f offset;
                // Weighted per bone, so a vertex shared with the torso moves only by the arm's share.
                for (const auto& [bone, weight] : influences)
                {
                    const auto& info = mData->mBones[bone];
                    const auto factor = std::find_if(factors.begin(), factors.end(),
                        [&](const auto& item) { return Misc::StringUtils::ciEqual(item.first, info.mName); });
                    if (factor == factors.end() || weight <= 0.f)
                        continue;
                    osg::Vec3f local = original * info.mInvBindMatrix;
                    local.y() *= factor->second;
                    local.z() *= factor->second;
                    offset += (local * osg::Matrixf::inverse(info.mInvBindMatrix) - original) * weight;
                }
                if (offset.length2() > 0.f)
                {
                    (*vertices)[index] = original + offset;
                    changed = true;
                }
            }
        }
        if (!changed)
            return;
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry(*mSourceGeometry, osg::CopyOp::SHALLOW_COPY);
        geometry->setVertexArray(vertices);
        setSourceGeometry(geometry);
    }

    void RigGeometry::removeTrianglesOfBones(const std::vector<std::string>& bones)
    {
        if (!mData || !mSourceGeometry)
            return;
        const auto* source = mSourceGeometry->getVertexArray();
        if (!source)
            return;
        // A vertex belongs to these bones when they hold most of its weight.
        std::vector<char> owned(source->getNumElements(), 0);
        for (const auto& [influences, list] : mData->mInfluences)
        {
            float share = 0.f;
            for (const auto& [bone, weight] : influences)
                for (const std::string& name : bones)
                    if (Misc::StringUtils::ciEqual(mData->mBones[bone].mName, name))
                        share += weight;
            if (share > .5f)
                for (const unsigned short index : list)
                    if (index < owned.size())
                        owned[index] = 1;
        }
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry(*mSourceGeometry, osg::CopyOp::SHALLOW_COPY);
        geometry->removePrimitiveSet(0, geometry->getNumPrimitiveSets());
        bool changed = false;
        for (unsigned int set = 0; set < mSourceGeometry->getNumPrimitiveSets(); ++set)
        {
            auto* primitives = mSourceGeometry->getPrimitiveSet(set);
            auto* elements = primitives->getDrawElements();
            if (!elements || primitives->getMode() != GL_TRIANGLES)
            {
                geometry->addPrimitiveSet(primitives);
                continue;
            }
            osg::ref_ptr<osg::DrawElementsUInt> kept = new osg::DrawElementsUInt(GL_TRIANGLES);
            for (unsigned int i = 0; i + 2 < elements->getNumIndices(); i += 3)
            {
                const unsigned int a = elements->index(i), b = elements->index(i + 1), d = elements->index(i + 2);
                if (a < owned.size() && b < owned.size() && d < owned.size() && owned[a] && owned[b] && owned[d])
                {
                    changed = true;
                    continue;
                }
                kept->push_back(a);
                kept->push_back(b);
                kept->push_back(d);
            }
            if (kept->size())
                geometry->addPrimitiveSet(kept);
        }
        if (changed)
            setSourceGeometry(geometry);
    }

    osg::Matrixf RigGeometry::getBoneMatrix(std::size_t index) const
    {
        auto found=mBonePoseOverrides.find(mData->mBones[index].mName);
        if(found!=mBonePoseOverrides.end() && found->second.anchorNode)
            return found->second.relative * found->second.anchorNode->mMatrixInSkeletonSpace;
        return mNodes[index]->mMatrixInSkeletonSpace;
    }

    bool RigGeometry::initFromParentSkeleton(osg::NodeVisitor* nv)
    {
        const osg::NodePath& path = nv->getNodePath();
        for (osg::NodePath::const_reverse_iterator it = path.rbegin() + 1; it != path.rend(); ++it)
        {
            osg::Node* node = *it;
            if (node->asTransform())
                continue;
            if (Skeleton* skel = dynamic_cast<Skeleton*>(node))
            {
                mSkeleton = skel;
                break;
            }
        }

        if (!mSkeleton)
        {
            Log(Debug::Error) << "Error: A RigGeometry did not find its parent skeleton";
            return false;
        }

        if (!mData)
        {
            Log(Debug::Error) << "Error: No influence data set on RigGeometry";
            return false;
        }

        mNodes.clear();
        for (const BoneInfo& info : mData->mBones)
        {
            mNodes.push_back(mSkeleton->getBone(info.mName));
            if (!mNodes.back())
                Log(Debug::Error) << "Error: RigGeometry did not find bone " << info.mName;
        }

        for(auto& [name,pose]:mBonePoseOverrides)
            pose.anchorNode=mSkeleton->getBone(pose.anchor);
        return true;
    }

    void RigGeometry::cull(osg::NodeVisitor* nv)
    {
        if (!mSkeleton)
        {
            // The UpdateVisitor normally links the skeleton before we cull. If it hasn't yet - e.g.
            // the geometry was attached and culled in the same frame, or it's rendered in a
            // character-preview scene - recover by finding the parent skeleton now. That recovery
            // is common and harmless, so only a genuine failure to find a parent skeleton is worth
            // an error; the recoverable case is logged at Debug to avoid spamming every frame.
            if (!initFromParentSkeleton(nv))
            {
                Log(Debug::Error) << "Error: RigGeometry rendering with no skeleton and no parent "
                                     "skeleton could be found; skipping.";
                return;
            }
            Log(Debug::Debug) << "RigGeometry culled before its skeleton was linked by the "
                                 "UpdateVisitor; recovered from the parent skeleton.";
        }

        unsigned int traversalNumber = nv->getTraversalNumber();
        // Reuse the last result when already skinned this frame, or when the bones have not moved since: the
        // skeleton is inactive, or its update was skipped this frame (off screen or distant animation LOD).
        if (mLastFrameNumber == traversalNumber
            || (mLastFrameNumber != 0 && (!mSkeleton->getActive() || mSkeleton->isPoseFrozen(traversalNumber))))
        {
            osg::Geometry& geom = *mGeometry[mCurrentBuffer];
            nv->pushOntoNodePath(&geom);
            nv->apply(geom);
            nv->popFromNodePath();
            if (mSurfaceDecals)
                mSurfaceDecals->cull(geom, *static_cast<osgUtil::CullVisitor*>(nv));
            return;
        }
        if (mLastFrameNumber != 0)
            mCurrentBuffer ^= 1u;
        mLastFrameNumber = traversalNumber;
        osg::Geometry& geom = *mGeometry[mCurrentBuffer];

        mSkeleton->updateBoneMatrices(traversalNumber);

//## VR_PATCH BEGIN
        // Tracking in VR updates bone matrices out of order, and forces bounds to be recalculated during cull.
        if (mSkeleton->isTracked())
            updateBounds(nv);

//## VR_PATCH END
        // skinning
        const osg::Vec3Array* positionSrc = static_cast<osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        const osg::Vec3Array* normalSrc = static_cast<osg::Vec3Array*>(mSourceGeometry->getNormalArray());
        const osg::Vec4Array* tangentSrc = mSourceTangents;

        osg::Vec3Array* positionDst = static_cast<osg::Vec3Array*>(geom.getVertexArray());
        osg::Vec3Array* normalDst = static_cast<osg::Vec3Array*>(geom.getNormalArray());
        osg::Vec4Array* tangentDst = static_cast<osg::Vec4Array*>(geom.getTexCoordArray(7));

        // Shadowglass v8 opt-in animation-pivot compensation. ONLY marker-tagged meshes.
        // Each offset is based on artist-supplied joint targets, in bind-pose TES3 units.
        // The standard skinning path is preserved for every other mesh.
        const bool shadowglassJointRetarget = getName().find("SGRETARGETV8") != std::string::npos;
        const auto shadowglassPivotOffset = [](const std::string& name) -> osg::Vec3f
        {
            if (name == "Bip01 L Thigh" || name == "Bip01 R Thigh")
                return osg::Vec3f(0.4522f, -0.5829f, 8.2710f);
            if (name == "Bip01 L Calf" || name == "Bip01 L Foot" || name == "Bip01 L Toe0")
                return osg::Vec3f(2.2732f, 1.6904f, 12.2443f);
            if (name == "Bip01 R Calf" || name == "Bip01 R Foot" || name == "Bip01 R Toe0")
                return osg::Vec3f(-2.4751f, 1.5880f, 12.0401f);
            return osg::Vec3f(0.f, 0.f, 0.f);
        };
        std::vector<osg::Matrixf> boneMatrices(mNodes.size());
        std::vector<Bone*>::const_iterator bone = mNodes.begin();
        std::vector<BoneInfo>::const_iterator boneInfo = mData->mBones.begin();
        for (osg::Matrixf& boneMat : boneMatrices)
        {
            if (*bone != nullptr)
            {
                boneMat = boneInfo->mInvBindMatrix * getBoneMatrix(std::distance(mNodes.cbegin(), bone));
                if (shadowglassJointRetarget)
                {
                    const osg::Vec3f offset = shadowglassPivotOffset(boneInfo->mName);
                    if (offset.length2() > 0.f)
                    {
                        // OSG uses row-vector preMult matrices. Conjugation shifts the
                        // effective bend center while leaving the T-pose unchanged.
                        boneMat = osg::Matrixf::translate(-offset) * boneMat * osg::Matrixf::translate(offset);
                    }
                }
            }
            ++bone;
            ++boneInfo;
        }

        osg::Matrixf transform;
        if (mSkinToSkelMatrix)
            transform = (*mSkinToSkelMatrix) * mData->mTransform;
        else
            transform = mData->mTransform;

        for (const auto& [influences, vertices] : mData->mInfluences)
        {
            osg::Matrixf resultMat(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1);

            for (const auto& [index, weight] : influences)
            {
                // Malformed NiSkinData can reference a bone index past our bone list; skip it
                // rather than read out of bounds (mNodes/boneMatrices are sized to mData->mBones).
                if (index >= mNodes.size() || mNodes[index] == nullptr)
                    continue;
                const float* boneMatPtr = boneMatrices[index].ptr();
                float* resultMatPtr = resultMat.ptr();
                for (int i = 0; i < 16; ++i, ++resultMatPtr, ++boneMatPtr)
                    if (i % 4 != 3)
                        *resultMatPtr += *boneMatPtr * weight;
            }

            resultMat *= transform;

            for (unsigned short vertex : vertices)
            {
                // Skip skin vertex indices that fall outside the geometry (malformed NiSkinData
                // authored for a different vertex count). Writing past the destination vertex array
                // corrupts the heap and crashes later in an unrelated allocation.
                if (vertex >= positionDst->size())
                    continue;
                (*positionDst)[vertex] = resultMat.preMult((*positionSrc)[vertex]);
                if (normalDst)
                    (*normalDst)[vertex] = osg::Matrixf::transform3x3((*normalSrc)[vertex], resultMat);

                if (tangentDst)
                {
                    const osg::Vec4f& srcTangent = (*tangentSrc)[vertex];
                    osg::Vec3f transformedTangent = osg::Matrixf::transform3x3(
                        osg::Vec3f(srcTangent.x(), srcTangent.y(), srcTangent.z()), resultMat);
                    (*tangentDst)[vertex] = osg::Vec4f(transformedTangent, srcTangent.w());
                }
            }
        }

        if (Settings::game().mSelfContactDeform)
            applySelfContact(*positionDst, transform);

        positionDst->dirty();
        if (normalDst)
            normalDst->dirty();
        if (tangentDst)
            tangentDst->dirty();

        geom.osg::Drawable::dirtyGLObjects();

        nv->pushOntoNodePath(&geom);
        nv->apply(geom);
        nv->popFromNodePath();
        if (mSurfaceDecals)
            mSurfaceDecals->cull(geom, *static_cast<osgUtil::CullVisitor*>(nv));
    }

    // Self contact ("pillow"). After skinning, push this mesh's vertices out of soft capsules around the actor's
    // own arms: upper arm (its shoulder third left out, it starts inside the torso), forearm, and hand + fingers.
    // Push magnitude for a vertex at distance d from a capsule axis of radius R, softness s (C1, Huber-like):
    //   d >= R + s : 0;   R - s < d < R + s : (R + s - d)^2 / 4s;   d <= R - s : R - d
    // so the surface eases in around the limb (a cushioned dent, not a hard cut) and is capped at "max push".
    // Influence groups weighted to an arm (clavicle .. fingers of one side, share > 0.15) are never pushed by that
    // side's capsules, so an arm never pushes its own skin.
    void RigGeometry::applySelfContact(osg::Vec3Array& positions, const osg::Matrixf& transform)
    {
        const auto& cfg = Settings::game();
        if (mContactEligible < 0)
        {
            const std::string lower = Misc::StringUtils::lowerCase(getName());
            mContactEligible = lower.find("pillow") != std::string::npos ? 1 : 0;
        }
        if (!mContactEligible && !cfg.mSelfContactAllMeshes)
            return;

        if (mContactSkeleton != mSkeleton)
        {
            static const std::array<const char*, 8> names = { "Bip01 L UpperArm", "Bip01 L Forearm", "Bip01 L Hand",
                "Bip01 L Finger2", "Bip01 R UpperArm", "Bip01 R Forearm", "Bip01 R Hand", "Bip01 R Finger2" };
            for (std::size_t i = 0; i < names.size(); ++i)
                mContactBones[i] = mSkeleton->getBone(names[i]);
            mContactSkeleton = mSkeleton;
        }

        if (mContactMaskData != mData.get())
        {
            mContactMask.assign(mData->mInfluences.size(), 0);
            const auto armSide = [](const std::string& name) -> int {
                const std::string n = Misc::StringUtils::lowerCase(name);
                const bool arm = n.find("clavicle") != std::string::npos || n.find("upperarm") != std::string::npos
                    || n.find("forearm") != std::string::npos || n.find("hand") != std::string::npos
                    || n.find("finger") != std::string::npos;
                if (!arm)
                    return -1;
                if (n.find(" l ") != std::string::npos)
                    return 0;
                if (n.find(" r ") != std::string::npos)
                    return 1;
                return -1;
            };
            for (std::size_t g = 0; g < mData->mInfluences.size(); ++g)
            {
                float share[2] = { 0.f, 0.f };
                for (const auto& [index, weight] : mData->mInfluences[g].first)
                {
                    if (index >= mData->mBones.size())
                        continue;
                    const int side = armSide(mData->mBones[index].mName);
                    if (side >= 0)
                        share[side] += weight;
                }
                mContactMask[g] = (share[0] > 0.15f ? 1u : 0u) | (share[1] > 0.15f ? 2u : 0u);
            }
            mContactMaskData = mData.get();
        }

        struct Capsule
        {
            osg::Vec3f a, b;
            float r;
            int side;
        };
        std::array<Capsule, 6> caps;
        std::size_t numCaps = 0;
        const float soft = cfg.mSelfContactSoftness;
        const float maxPush = cfg.mSelfContactMaxPush;
        const auto pos = [&](std::size_t i) -> osg::Vec3f {
            return transform.preMult(osg::Vec3f(mContactBones[i]->mMatrixInSkeletonSpace.getTrans()));
        };
        for (int side = 0; side < 2; ++side)
        {
            const std::size_t o = side * 4;
            if (!mContactBones[o] || !mContactBones[o + 1] || !mContactBones[o + 2])
                continue;
            const osg::Vec3f upper = pos(o), fore = pos(o + 1), hand = pos(o + 2);
            const osg::Vec3f handDir = mContactBones[o + 3] ? (pos(o + 3) - hand) * 1.6f : (hand - fore) * 0.4f;
            const float ru = cfg.mSelfContactUpperArmRadius, rf = cfg.mSelfContactForearmRadius,
                        rh = cfg.mSelfContactHandRadius;
            if (ru > 0.f)
                caps[numCaps++] = { upper + (fore - upper) * 0.35f, fore, ru, side };
            if (rf > 0.f)
                caps[numCaps++] = { fore, hand, rf, side };
            if (rh > 0.f)
                caps[numCaps++] = { hand, hand + handDir, rh, side };
        }
        if (numCaps == 0)
            return;

        osg::BoundingBoxf reach;
        for (std::size_t c = 0; c < numCaps; ++c)
        {
            const float e = caps[c].r + soft;
            reach.expandBy(caps[c].a - osg::Vec3f(e, e, e));
            reach.expandBy(caps[c].a + osg::Vec3f(e, e, e));
            reach.expandBy(caps[c].b - osg::Vec3f(e, e, e));
            reach.expandBy(caps[c].b + osg::Vec3f(e, e, e));
        }

        std::size_t pushed = 0;
        float worst = 0.f;
        const auto timeStart = std::chrono::steady_clock::now();
        for (std::size_t g = 0; g < mData->mInfluences.size(); ++g)
        {
            const std::uint8_t mask = mContactMask[g];
            if (mask == 3u)
                continue;
            for (unsigned short vertex : mData->mInfluences[g].second)
            {
                if (vertex >= positions.size())
                    continue;
                osg::Vec3f& v = positions[vertex];
                if (!reach.contains(v))
                    continue;
                osg::Vec3f push;
                for (std::size_t c = 0; c < numCaps; ++c)
                {
                    const Capsule& cap = caps[c];
                    if (mask & (1u << cap.side))
                        continue;
                    const osg::Vec3f ab = cap.b - cap.a;
                    const float len2 = ab.length2();
                    const float t = len2 > 0.f ? std::clamp(((v - cap.a) * ab) / len2, 0.f, 1.f) : 0.f;
                    const osg::Vec3f closest = cap.a + ab * t;
                    osg::Vec3f away = v - closest;
                    const float d = away.length();
                    if (d >= cap.r + soft || d < 1e-4f)
                        continue;
                    float m = d <= cap.r - soft ? cap.r - d : (cap.r + soft - d) * (cap.r + soft - d) / (4.f * soft);
                    m = std::min(m, maxPush);
                    push += away * (m / d);
                }
                const float pl = push.length();
                if (pl > maxPush)
                    push *= maxPush / pl;
                v += push;
                if (pl > 0.f)
                {
                    ++pushed;
                    worst = std::max(worst, std::min(pl, maxPush));
                }
            }
        }
        if (cfg.mSelfContactDebug)
        {
            static std::unordered_map<const RigGeometry*, unsigned int> lastLog;
            unsigned int& n = lastLog[this];
            if (++n % 120 == 1)
                Log(Debug::Warning) << "Self contact: " << getName() << " pushed " << pushed << " vertices, max "
                                    << worst << " units, "
                                    << std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - timeStart).count()
                                    << " us";
        }
    }

    void RigGeometry::updateBounds(osg::NodeVisitor* nv)
    {
        if (!mSkeleton)
        {
            if (!initFromParentSkeleton(nv))
                return;
        }

        if (!mSkeleton->getActive() && !mBoundsFirstFrame)
            return;
        mBoundsFirstFrame = false;

        mSkeleton->updateBoneMatrices(nv->getTraversalNumber());

        updateSkinToSkelMatrix(nv->getNodePath());

        osg::BoundingBox box;
        osg::Matrixf transform;
        if (mSkinToSkelMatrix)
            transform = (*mSkinToSkelMatrix) * mData->mTransform;
        else
            transform = mData->mTransform;

        size_t index = 0;
        for (const BoneInfo& info : mData->mBones)
        {
            const Bone* bone = mNodes[index++];
            if (bone == nullptr)
                continue;

            osg::BoundingSpheref bs = info.mBoundSphere;
            transformBoundingSphere(getBoneMatrix(index-1) * transform, bs);
            box.expandBy(bs);
        }

        if (box != _boundingBox)
        {
            _boundingBox = box;
            _boundingSphere = osg::BoundingSphere(_boundingBox);
            _boundingSphereComputed = true;
            for (unsigned int i = 0; i < getNumParents(); ++i)
                getParent(i)->dirtyBound();

            for (unsigned int i = 0; i < 2; ++i)
            {
                osg::Geometry& geom = *mGeometry[i];
                static_cast<CopyBoundingBoxCallback*>(geom.getComputeBoundingBoxCallback())->boundingBox = _boundingBox;
                static_cast<CopyBoundingSphereCallback*>(geom.getComputeBoundingSphereCallback())->boundingSphere
                    = _boundingSphere;
                geom.dirtyBound();
            }
        }
    }

    void RigGeometry::updateSkinToSkelMatrix(const osg::NodePath& nodePath)
    {
        if (mSkinToSkelMatrix)
            mSkinToSkelMatrix->makeIdentity();
        auto skeletonRoot = std::find(nodePath.begin(), nodePath.end(), mSkeleton);
        if (skeletonRoot == nodePath.end())
            return;
        skeletonRoot++;
        auto skinRoot = nodePath.end();
        if (!mData->mRootBone.empty())
            skinRoot = std::find_if(skeletonRoot, nodePath.end(),
                [&](const osg::Node* node) { return Misc::StringUtils::ciEqual(node->getName(), mData->mRootBone); });
        if (skinRoot == nodePath.end())
        {
            // Failed to find skin root, cancel out everything up till the trishape.
            // Our parent node is the trishape's transform
            skinRoot = nodePath.end() - 2;
            if ((*skinRoot)->getName() != getName()) // but maybe it can get optimized out
                skinRoot++;
        }
        else
            skinRoot++;
        for (auto it = skeletonRoot; it != skinRoot; ++it)
        {
            const osg::Node* node = *it;
            if (const osg::Transform* trans = node->asTransform())
            {
                const osg::MatrixTransform* matrixTrans = trans->asMatrixTransform();
                if (matrixTrans && matrixTrans->getMatrix().isIdentity())
                    continue;
                if (!mSkinToSkelMatrix)
                    mSkinToSkelMatrix = new osg::RefMatrix;
                trans->computeWorldToLocalMatrix(*mSkinToSkelMatrix, nullptr);
            }
        }
    }

    void RigGeometry::makeInfluenceDataUnique()
    {
        if (mData && mData->referenceCount() > 1)
            mData = new InfluenceData(*mData);
    }

    void RigGeometry::setBoneInfo(std::vector<BoneInfo>&& bones)
    {
        if (!mData)
            mData = new InfluenceData;

        mData->mBones = std::move(bones);
    }

    void RigGeometry::setInfluences(const std::vector<BoneWeights>& influences)
    {
        if (!mData)
            mData = new InfluenceData;

        std::map<BoneWeights, VertexList> influencesToVertices;
        for (size_t i = 0; i < influences.size(); i++)
            influencesToVertices[influences[i]].emplace_back(static_cast<VertexList::value_type>(i));
        influencesToVertices.erase(BoneWeights());

        mData->mInfluences.reserve(influencesToVertices.size());
        mData->mInfluences.assign(influencesToVertices.begin(), influencesToVertices.end());
    }

    void RigGeometry::setTransform(osg::Matrixf&& transform)
    {
        if (!mData)
            mData = new InfluenceData;
        mData->mTransform = transform;
    }

    void RigGeometry::setRootBone(std::string_view name)
    {
        if (!mData)
            mData = new InfluenceData;
        mData->mRootBone = name;
    }

    void RigGeometry::accept(osg::NodeVisitor& nv)
    {
        if (!nv.validNodeMask(*this))
            return;

        nv.pushOntoNodePath(this);

        if (nv.getVisitorType() == osg::NodeVisitor::CULL_VISITOR)
        {
            // The cull visitor won't be applied to the node itself,
            // but we want to use its state to render the child geometry.
            osg::StateSet* stateset = getStateSet();
            osgUtil::CullVisitor* cv = static_cast<osgUtil::CullVisitor*>(&nv);
            if (stateset)
                cv->pushStateSet(stateset);

            cull(&nv);
            if (stateset)
                cv->popStateSet();
        }
        else if (nv.getVisitorType() == osg::NodeVisitor::UPDATE_VISITOR)
            updateBounds(&nv);
        else
            nv.apply(*this);

        nv.popFromNodePath();
    }

    void RigGeometry::accept(osg::PrimitiveFunctor& func) const
    {
        mGeometry[mCurrentBuffer]->accept(func);
    }
}
