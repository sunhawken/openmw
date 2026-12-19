#include "riggeometry.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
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
    osg::Matrix computeLocalToWorldUnmasked(const osg::NodePath& path, bool ignoreCameras)
    {
        osg::Matrix matrix;
        std::size_t start = 0;
        if (ignoreCameras)
        {
            for (std::size_t j = path.size(); j-- > 0;)
            {
                if (const osg::Camera* camera = path[j]->asCamera())
                {
                    if (camera->getReferenceFrame() != osg::Transform::RELATIVE_RF || camera->getNumParents() == 0)
                    {
                        start = j + 1;
                        break;
                    }
                }
            }
        }
        for (std::size_t i = start; i < path.size(); ++i)
            if (const osg::Transform* transform = path[i]->asTransform())
                transform->computeLocalToWorldMatrix(matrix, nullptr);
        return matrix;
    }

    RigGeometry::RigGeometry()
    {
        setNumChildrenRequiringUpdateTraversal(1);
        // update done in accept(NodeVisitor&)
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
        mSkinPoses.reset();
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
        if (!mData || !mSourceGeometry || path.size() < 2) return {};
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
        // A directly attached, unnamed rig may have the same name as its
        // skeleton. Never put the compensation endpoint before its beginning.
        if (skinRoot <= skel)
            skinRoot = skel + 1;
        osg::Matrix compensation;
        for (auto it = skel + 1; it != skinRoot; ++it)
            if (const auto* transform = (*it)->asTransform())
                transform->computeWorldToLocalMatrix(compensation, nullptr);
        osg::Matrixf skeletonInverse, drawableWorld;
        if (referenceOrigin)
        {
            auto skeletonWorld = computeLocalToWorldUnmasked(osg::NodePath(path.begin(), skel + 1));
            auto localDrawableWorld = computeLocalToWorldUnmasked(path);
            skeletonWorld.setTrans(skeletonWorld.getTrans() - *referenceOrigin);
            localDrawableWorld.setTrans(localDrawableWorld.getTrans() - *referenceOrigin);
            skeletonInverse = osg::Matrixf::inverse(skeletonWorld);
            drawableWorld = localDrawableWorld;
        }
        else
        {
            // Head and bisection snapshots evaluate the full skeleton path.
            skeletonInverse = osg::Matrixf::inverse(
                computeLocalToWorldUnmasked(osg::NodePath(path.begin(), skel + 1)));
            drawableWorld = computeLocalToWorldUnmasked(path);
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

    void RigGeometry::accumulateBoneWeights(std::string_view name, std::vector<float>& weights) const
    {
        if (!mData)
            return;
        for (const auto& [influences, vertices] : mData->mInfluences)
            for (const auto& [index, weight] : influences)
                if (weight > 0.f && Misc::StringUtils::ciEqual(mData->mBones[index].mName, name))
                {
                    for (unsigned short vertex : vertices)
                        if (vertex < weights.size())
                            weights[vertex] += weight;
                    break;
                }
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

    std::vector<RigGeometry::DominantVertex> RigGeometry::collectDominantBoneVertices(const osg::NodePath& path,
        const std::function<std::optional<osg::Matrixf>(std::string_view)>& boneWorld) const
    {
        std::vector<DominantVertex> result;
        if (!mData || !mSourceGeometry || path.size() < 2)
            return result;
        const auto* sourcePositions = dynamic_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
        if (!sourcePositions || sourcePositions->empty())
            return result;
        auto skel = std::find_if(path.begin(), path.end(), [](osg::Node* n) {
            return dynamic_cast<Skeleton*>(n) != nullptr;
        });
        if (skel == path.end())
            return result;
        auto skinRoot = path.end();
        if (!mData->mRootBone.empty())
            skinRoot = std::find_if(skel + 1, path.end(), [&](osg::Node* n) {
                return Misc::StringUtils::ciEqual(n->getName(), mData->mRootBone);
            });
        if (skinRoot == path.end())
        {
            skinRoot = path.end() - 2;
            if ((*skinRoot)->getName() != getName())
                ++skinRoot;
        }
        else
            ++skinRoot;
        if (skinRoot <= skel)
            skinRoot = skel + 1;
        osg::Matrix compensation;
        for (auto it = skel + 1; it != skinRoot; ++it)
            if (const auto* transform = (*it)->asTransform())
                transform->computeWorldToLocalMatrix(compensation, nullptr);
        const osg::Matrixf skeletonInverse
            = osg::Matrixf::inverse(computeLocalToWorldUnmasked(osg::NodePath(path.begin(), skel + 1)));
        const osg::Matrixf drawableWorld = computeLocalToWorldUnmasked(path);
        const osg::Matrixf suffix = osg::Matrixf(compensation) * mData->mTransform * drawableWorld;
        std::vector<std::optional<osg::Matrixf>> matrices;
        matrices.reserve(mData->mBones.size());
        for (const auto& info : mData->mBones)
        {
            if (auto world = boneWorld(info.mName))
                matrices.emplace_back(info.mInvBindMatrix * *world * skeletonInverse);
            else
                matrices.emplace_back(std::nullopt);
        }
        result.reserve(sourcePositions->size());
        for (const auto& [influences, vertices] : mData->mInfluences)
        {
            std::size_t bestBone = mData->mBones.size();
            float bestWeight = 0.f;
            float totalWeight = 0.f;
            osg::Matrixf matrix(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1);
            for (const auto& [index, weight] : influences)
            {
                if (index >= matrices.size() || !matrices[index] || weight <= 0.f)
                    continue;
                totalWeight += weight;
                if (weight > bestWeight)
                {
                    bestWeight = weight;
                    bestBone = index;
                }
                for (int i = 0; i < 16; ++i)
                    if (i % 4 != 3)
                        matrix.ptr()[i] += matrices[index]->ptr()[i] * weight;
            }
            if (bestBone >= mData->mBones.size() || totalWeight <= 1e-4f)
                continue;
            if (std::abs(totalWeight - 1.f) > 1e-3f)
            {
                const float invTotal = 1.f / totalWeight;
                for (int i = 0; i < 16; ++i)
                    if (i % 4 != 3)
                        matrix.ptr()[i] *= invTotal;
            }
            matrix *= suffix;
            const std::string& ownerName = mData->mBones[bestBone].mName;
            for (unsigned short vertex : vertices)
            {
                if (vertex >= sourcePositions->size())
                    continue;
                const osg::Vec3f pos = (*sourcePositions)[vertex] * matrix;
                if (std::isfinite(pos.x()) && std::isfinite(pos.y()) && std::isfinite(pos.z()))
                    result.push_back({ ownerName, pos, bestWeight / totalWeight });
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

    void RigGeometry::retainTrianglesOfBones(const std::vector<std::string>& bones)
    {
        if (!mData || !mSourceGeometry || !mSourceGeometry->getVertexArray())
            return;
        std::vector<bool> retainedBones(mData->mBones.size(), false);
        for (std::size_t index = 0; index < retainedBones.size(); ++index)
            retainedBones[index] = std::any_of(bones.begin(), bones.end(), [&](const std::string& name) {
                return Misc::StringUtils::ciEqual(mData->mBones[index].mName, name);
            });
        std::vector<bool> retainedVertices(mSourceGeometry->getVertexArray()->getNumElements(), false);
        osg::ref_ptr<InfluenceData> data = new InfluenceData(*mData);
        data->mInfluences.clear();
        bool changed = false;
        for (const auto& [weights, vertices] : mData->mInfluences)
        {
            float retainedWeight = 0.f, totalWeight = 0.f;
            for (const auto& [bone, weight] : weights)
            {
                totalWeight += weight;
                if (retainedBones[bone])
                    retainedWeight += weight;
            }
            if (!(retainedWeight > totalWeight * .5f) || !(retainedWeight > 0.f))
            {
                changed = true;
                continue;
            }
            BoneWeights fitted;
            for (const auto& [bone, weight] : weights)
                if (retainedBones[bone] && weight > 0.f)
                    fitted.emplace_back(bone, weight / retainedWeight);
            changed = changed || fitted != weights;
            data->mInfluences.emplace_back(std::move(fitted), vertices);
            for (const auto vertex : vertices)
                if (vertex < retainedVertices.size())
                    retainedVertices[vertex] = true;
        }
        // Empty influence lists are omitted by setInfluences. Even unchanged arm
        // weights do not mean that every indexed vertex belongs to an arm.
        for (unsigned int set = 0; !changed && set < mSourceGeometry->getNumPrimitiveSets(); ++set)
        {
            const auto* primitives = mSourceGeometry->getPrimitiveSet(set);
            for (unsigned int i = 0; i < primitives->getNumIndices(); ++i)
            {
                const auto vertex = primitives->index(i);
                if (vertex >= retainedVertices.size() || !retainedVertices[vertex])
                {
                    changed = true;
                    break;
                }
            }
        }
        if (!changed)
            return;

        struct ArmTriangles
        {
            const std::vector<bool>* vertices = nullptr;
            osg::DrawElementsUInt* indices = nullptr;
            void operator()(unsigned int a, unsigned int b, unsigned int c)
            {
                if (a < vertices->size() && b < vertices->size() && c < vertices->size()
                    && (*vertices)[a] && (*vertices)[b] && (*vertices)[c])
                {
                    indices->push_back(a);
                    indices->push_back(b);
                    indices->push_back(c);
                }
            }
        };
        osg::ref_ptr<osg::DrawElementsUInt> indices = new osg::DrawElementsUInt(GL_TRIANGLES);
        osg::TriangleIndexFunctor<ArmTriangles> triangles;
        triangles.vertices = &retainedVertices;
        triangles.indices = indices;
        mSourceGeometry->accept(triangles);
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry(*mSourceGeometry, osg::CopyOp::SHALLOW_COPY);
        geometry->removePrimitiveSet(0, geometry->getNumPrimitiveSets());
        if (!indices->empty())
            geometry->addPrimitiveSet(indices);
        mData = std::move(data); // Detach shared skin weights for this arm instance only.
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

    bool RigGeometry::SkinPose::matches(const SkinPose& previous) const
    {
        // Exact comparison keeps slow animation and morphing responsive, while
        // sleeping physical poses and paused animations need no vertex uploads.
        return sourceVersions == previous.sourceVersions && transform == previous.transform && bones == previous.bones;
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
        registerContactRole();

        const auto draw = [&](osg::Geometry& geom) {
            nv->pushOntoNodePath(&geom);
            nv->apply(geom);
            nv->popFromNodePath();
            if (mSurfaceDecals)
                mSurfaceDecals->cull(geom, *static_cast<osgUtil::CullVisitor*>(nv));
        };
        if (osg::Geometry* skinned = skinIfNeeded(nv->getTraversalNumber(), nv))
            draw(*skinned);
    }

    osg::Geometry* RigGeometry::skinIfNeeded(unsigned int traversalNumber, osg::NodeVisitor* nv)
    {
        if (!mSkeleton || !mData || !mSourceGeometry)
            return nullptr;
        // Reuse the last result when already skinned this frame, or when the bones have not moved since: the
        // skeleton is inactive, or its update was skipped this frame (off screen or distant animation LOD).
        if (mLastFrameNumber == traversalNumber
            || (mLastFrameNumber != 0 && (!mSkeleton->getActive() || mSkeleton->isPoseFrozen(traversalNumber))))
            return mGeometry[mCurrentBuffer].get();
        if (mLastFrameNumber != 0)
            mCurrentBuffer ^= 1u;
        mLastFrameNumber = traversalNumber;
        osg::Geometry& geom = *mGeometry[mCurrentBuffer];

        mSkeleton->updateBoneMatrices(traversalNumber);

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
        SkinPose pose{ std::vector<osg::Matrixf>(mNodes.size()), mData->mTransform,
            { positionSrc->getModifiedCount(), normalSrc ? normalSrc->getModifiedCount() : 0u,
                tangentSrc ? tangentSrc->getModifiedCount() : 0u } };
        std::vector<Bone*>::const_iterator bone = mNodes.begin();
        std::vector<BoneInfo>::const_iterator boneInfo = mData->mBones.begin();
        for (osg::Matrixf& boneMat : pose.bones)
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

        if (mSkinToSkelMatrix)
            pose.transform = (*mSkinToSkelMatrix) * mData->mTransform;

        // Both render buffers keep their last skin pose. A resting corpse can
        // stay active so it can be moved again, with no need to skin or upload
        // its unchanged mesh and blood patches on every traversal.
        if (!mSkinPoses)
            mSkinPoses = std::make_unique<std::array<std::optional<SkinPose>, 2>>();
        const auto& previous = (*mSkinPoses)[mCurrentBuffer];
        // A pillow receiver's buffer holds last frame's contact deformation: always reskin it while self contact
        // runs, or the solve would push the same skin twice
        const bool contactActive
            = mContactRole == 1 && (Settings::game().mSelfContactDeform || Settings::game().mSelfContactDebug);
        if (!contactActive && previous && pose.matches(*previous))
            return &geom;

        for (const auto& [influences, vertices] : mData->mInfluences)
        {
            osg::Matrixf resultMat(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1);

            for (const auto& [index, weight] : influences)
            {
                // Malformed NiSkinData can reference a bone index past our bone list; skip it
                // rather than read out of bounds (mNodes/boneMatrices are sized to mData->mBones).
                if (index >= mNodes.size() || mNodes[index] == nullptr)
                    continue;
                const float* boneMatPtr = pose.bones[index].ptr();
                float* resultMatPtr = resultMat.ptr();
                for (int i = 0; i < 16; ++i, ++resultMatPtr, ++boneMatPtr)
                    if (i % 4 != 3)
                        *resultMatPtr += *boneMatPtr * weight;
            }

            resultMat *= pose.transform;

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

        mLastTransform = pose.transform;
        (*mSkinPoses)[mCurrentBuffer] = std::move(pose);

        if (contactActive)
            applySelfContact(geom, traversalNumber);

        positionDst->dirty();
        if (normalDst)
            normalDst->dirty();
        if (tangentDst)
            tangentDst->dirty();

        geom.osg::Drawable::dirtyGLObjects();
        return &geom;
    }

    // ---------------------------------------------------------------------------------------------------------
    // Self contact ("pillow") on the REAL arm geometry.
    //
    // Colliders: this actor's own skinned arm parts (shape names "Tri Left/Right Upper Arm|Forearm|Wrist|Hand ...").
    // Receivers: shapes whose name contains "pillow" (or every other skinned shape with "self contact all meshes").
    // Each frame, for a receiver:
    //  1. every collider is skinned for this frame (on demand, so there is no one-frame lag) and its vertices and
    //     normals are brought into the receiver's output space through skeleton space;
    //  2. the collider triangles go into a uniform hash grid; each receiver vertex near them finds the closest point
    //     on the real arm surface, and the interpolated collider normal there says inside (< 0) or outside;
    //  3. signed distance sd -> push along that normal, C1 and Huber-like around the target sd = margin:
    //       sd >= m + s : 0;   m - s < sd < m + s : (m + s - sd)^2 / 4s;   sd <= m - s : m - sd
    //     so skin inside the arm ends up on its surface and skin just outside eases away (soft contact rim);
    //  4. pillow spread: the push dilates over the receiver mesh (welded across UV seams) ring by ring with a
    //     falloff, never below a vertex's own direct push, so the flesh around a contact rounds into it;
    //  5. normals of moved vertices follow the change of the local surface, so the dent shows in the shading.
    // Skin that mostly follows an arm (share > 0.5) is never pushed by that arm.
    // ---------------------------------------------------------------------------------------------------------
    void RigGeometry::registerContactRole()
    {
        if (mContactRole < 0)
        {
            const std::string n = Misc::StringUtils::lowerCase(getName());
            const bool left = n.rfind("tri left", 0) == 0, right = n.rfind("tri right", 0) == 0;
            const bool arm = n.find("upper arm") != std::string::npos || n.find("forearm") != std::string::npos
                || n.find("wrist") != std::string::npos || n.find(" hand") != std::string::npos;
            if ((left || right) && arm)
            {
                mContactRole = 2;
                mContactSide = left ? 0 : 1;
            }
            else if (n.find("pillow") != std::string::npos || Settings::game().mSelfContactAllMeshes)
                mContactRole = 1;
            else
                mContactRole = 0;
        }
        if (mContactRole >= 1 && mSkeleton && mContactRegisteredOn != mSkeleton)
        {
            if (mContactRole == 2)
                mSkeleton->addContactCollider(this);
            else
                mSkeleton->addContactReceiver(this);
            mContactRegisteredOn = mSkeleton;
        }
    }

    const std::vector<unsigned int>& RigGeometry::contactTriangles()
    {
        if (!mContactTrisBuilt && mSourceGeometry)
        {
            struct Collect
            {
                std::vector<unsigned int>* out = nullptr;
                void operator()(unsigned i1, unsigned i2, unsigned i3)
                {
                    if (i1 == i2 || i2 == i3 || i1 == i3)
                        return;
                    out->push_back(i1);
                    out->push_back(i2);
                    out->push_back(i3);
                }
            };
            osg::TriangleIndexFunctor<Collect> collect;
            collect.out = &mContactTris;
            mSourceGeometry->accept(collect);
            mContactTrisBuilt = true;
        }
        return mContactTris;
    }

    const std::vector<std::uint8_t>& RigGeometry::contactVertexMask()
    {
        if (mContactMaskData != mData.get())
        {
            mContactMask.assign(mData->mInfluences.size(), 0);
            const auto armSide = [](const std::string& name) -> int {
                const std::string n = Misc::StringUtils::lowerCase(name);
                const bool arm = n.find("upperarm") != std::string::npos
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
                    if (index < mData->mBones.size())
                        if (const int side = armSide(mData->mBones[index].mName); side >= 0)
                            share[side] += weight;
                // only skin that mostly follows an arm is skipped for that arm; the shoulder, armpit and side of
                // the chest stay receivers (the facing test keeps the arm's own seam from pushing itself)
                mContactMask[g] = (share[0] > 0.5f ? 1u : 0u) | (share[1] > 0.5f ? 2u : 0u);
            }
            mContactMaskData = mData.get();
            const osg::Vec3Array* src = static_cast<const osg::Vec3Array*>(mSourceGeometry->getVertexArray());
            mContactVertexMask.assign(src ? src->size() : 0, 3u); // unskinned vertices: never pushed
            for (std::size_t g = 0; g < mData->mInfluences.size(); ++g)
                for (unsigned short v : mData->mInfluences[g].second)
                    if (v < mContactVertexMask.size())
                        mContactVertexMask[v] = mContactMask[g];
        }
        return mContactVertexMask;
    }

    namespace
    {
        // Ericson, Real-Time Collision Detection 5.1.5: closest point on triangle abc to p, with barycentrics.
        osg::Vec3f closestOnTriangle(const osg::Vec3f& p, const osg::Vec3f& a, const osg::Vec3f& b,
            const osg::Vec3f& c, float& u, float& v, float& w)
        {
            const osg::Vec3f ab = b - a, ac = c - a, ap = p - a;
            const float d1 = ab * ap, d2 = ac * ap;
            if (d1 <= 0.f && d2 <= 0.f) { u = 1; v = 0; w = 0; return a; }
            const osg::Vec3f bp = p - b;
            const float d3 = ab * bp, d4 = ac * bp;
            if (d3 >= 0.f && d4 <= d3) { u = 0; v = 1; w = 0; return b; }
            const float vc = d1 * d4 - d3 * d2;
            if (vc <= 0.f && d1 >= 0.f && d3 <= 0.f)
            {
                const float t = d1 / (d1 - d3);
                u = 1 - t; v = t; w = 0;
                return a + ab * t;
            }
            const osg::Vec3f cp = p - c;
            const float d5 = ab * cp, d6 = ac * cp;
            if (d6 >= 0.f && d5 <= d6) { u = 0; v = 0; w = 1; return c; }
            const float vb = d5 * d2 - d1 * d6;
            if (vb <= 0.f && d2 >= 0.f && d6 <= 0.f)
            {
                const float t = d2 / (d2 - d6);
                u = 1 - t; v = 0; w = t;
                return a + ac * t;
            }
            const float va = d3 * d6 - d5 * d4;
            if (va <= 0.f && (d4 - d3) >= 0.f && (d5 - d6) >= 0.f)
            {
                const float t = (d4 - d3) / ((d4 - d3) + (d5 - d6));
                u = 0; v = 1 - t; w = t;
                return b + (c - b) * t;
            }
            const float denom = 1.f / (va + vb + vc);
            v = vb * denom; w = vc * denom; u = 1.f - v - w;
            return a + ab * v + ac * w;
        }

    }

    namespace
    {
        // CPU time of this thread in microseconds (wall clock where no thread clock is available); debug only
        double contactCpuMicros()
        {
#if defined(__linux__)
            timespec ts;
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
            return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
#else
            return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
        }
    }

    struct ContactFrameCache
    {
        unsigned int frame{ ~0u };
        int colliders{ 0 };
        double buildUs{ 0.0 };
        std::vector<osg::Vec3f> v, n;
        std::vector<unsigned int> tri;
        std::vector<std::uint8_t> side;
        std::vector<osg::Vec4f> sphere; // per triangle: centre, radius
        osg::BoundingBoxf box;
        float cell{ 3.f };
        osg::Vec3f origin;
        int dim[3]{ 0, 0, 0 };
        std::vector<unsigned int> start, items; // CSR: cell -> triangle ids
        // the receivers' welded union surface (rebuilt when the set of receivers changes)
        unsigned int solveFrame{ ~0u };
        bool solving{ false };
        std::vector<const RigGeometry*> unionRigs;
        std::vector<std::size_t> unionBase; // first union vertex of each rig
        std::vector<unsigned int> weldOf; // union vertex -> weld id
        std::vector<std::uint16_t> rigOf; // union vertex -> receiver index
        std::vector<std::vector<unsigned int>> weldNb, weldVerts, weldTris; // weld id -> ...
        std::vector<unsigned int> unionTris; // union vertex ids
        std::vector<std::uint8_t> weldMask; // arm-side mask per weld id
        std::vector<unsigned int> weldRep; // one union vertex per weld id
        std::vector<std::uint8_t> weldBoundary; // on an open edge of the union (seam to an untagged part): held at 0
        std::vector<osg::Vec3f> prevD; // last frame's membrane solution (warm start)
        std::vector<osg::Vec3f> solveArm, solvePos, lastFinalD; // inputs and result of the last full solve
        std::vector<unsigned int> lastRegion;
        unsigned int prevFrame = 0;
        int cellOf(float f, int axis) const
        {
            const int c = static_cast<int>(std::floor((f - origin[axis]) / cell));
            return std::clamp(c, 0, dim[axis] - 1);
        }
        std::size_t index(int x, int y, int z) const
        {
            return (static_cast<std::size_t>(z) * dim[1] + y) * dim[0] + x;
        }
    };

    const ContactFrameCache* RigGeometry::contactCacheFor(Skeleton& skel, unsigned int traversalNumber)
    {
        std::shared_ptr<ContactFrameCache>& slot = skel.contactCache();
        if (!slot)
            slot = std::make_shared<ContactFrameCache>();
        ContactFrameCache& c = *slot;
        if (c.frame == traversalNumber)
            return &c;
        c.frame = traversalNumber;
        const double buildStart = contactCpuMicros();
        c.v.clear(); c.n.clear(); c.tri.clear(); c.side.clear(); c.sphere.clear(); c.items.clear(); c.start.clear();
        c.box.init();
        c.colliders = 0;
        const auto& cfg = Settings::game();
        for (RigGeometry* r : skel.getContactColliders())
        {
            if (r->mSkeleton != &skel)
                continue;
            osg::Geometry* g = r->skinIfNeeded(traversalNumber, nullptr);
            if (!g)
                continue;
            const osg::Vec3Array* pos = static_cast<const osg::Vec3Array*>(g->getVertexArray());
            const osg::Vec3Array* nor = static_cast<const osg::Vec3Array*>(g->getNormalArray());
            if (!pos || pos->empty())
                continue;
            ++c.colliders;
            const osg::Matrixf toSkel = osg::Matrixf::inverse(r->mLastTransform);
            const std::size_t base = c.v.size();
            for (std::size_t i = 0; i < pos->size(); ++i)
            {
                c.v.push_back(toSkel.preMult((*pos)[i]));
                osg::Vec3f nn = nor && i < nor->size() ? osg::Matrixf::transform3x3((*nor)[i], toSkel) : osg::Vec3f();
                nn.normalize();
                c.n.push_back(nn);
                c.box.expandBy(c.v.back());
            }
            const std::vector<unsigned int>& tris = r->contactTriangles();
            for (std::size_t t = 0; t + 2 < tris.size(); t += 3)
            {
                if (tris[t] >= pos->size() || tris[t + 1] >= pos->size() || tris[t + 2] >= pos->size())
                    continue;
                for (int k = 0; k < 3; ++k)
                    c.tri.push_back(static_cast<unsigned int>(base + tris[t + k]));
                c.side.push_back(static_cast<std::uint8_t>(r->mContactSide));
            }
        }
        if (c.tri.empty())
            return &c;
        c.sphere.resize(c.tri.size() / 3);
        for (std::size_t t = 0; t < c.sphere.size(); ++t)
        {
            const osg::Vec3f &a = c.v[c.tri[t * 3]], &b = c.v[c.tri[t * 3 + 1]], &cc = c.v[c.tri[t * 3 + 2]];
            const osg::Vec3f ctr = (a + b + cc) / 3.f;
            const float r = std::sqrt(std::max({ (a - ctr).length2(), (b - ctr).length2(), (cc - ctr).length2() }));
            c.sphere[t] = osg::Vec4f(ctr, r);
        }
        const float e = cfg.mSelfContactMargin + cfg.mSelfContactSoftness + cfg.mSelfContactMaxDepth;
        c.box.expandBy(c.box._min - osg::Vec3f(e, e, e));
        c.box.expandBy(c.box._max + osg::Vec3f(e, e, e));
        // triangle grid for the targeted deep-inside queries (each triangle in the cells its own box touches)
        c.cell = 2.5f;
        c.origin = c.box._min;
        for (int k = 0; k < 3; ++k)
            c.dim[k] = std::clamp(static_cast<int>(std::ceil((c.box._max[k] - c.box._min[k]) / c.cell)), 1, 256);
        const std::size_t ncell = static_cast<std::size_t>(c.dim[0]) * c.dim[1] * c.dim[2];
        const std::size_t ntri = c.tri.size() / 3;
        std::vector<unsigned int> count(ncell + 1, 0);
        const auto forCells = [&](std::size_t t, auto&& fn) {
            osg::BoundingBoxf tb;
            for (int k = 0; k < 3; ++k)
                tb.expandBy(c.v[c.tri[t * 3 + k]]);
            for (int z = c.cellOf(tb.zMin(), 2); z <= c.cellOf(tb.zMax(), 2); ++z)
                for (int y = c.cellOf(tb.yMin(), 1); y <= c.cellOf(tb.yMax(), 1); ++y)
                    for (int x = c.cellOf(tb.xMin(), 0); x <= c.cellOf(tb.xMax(), 0); ++x)
                        fn(c.index(x, y, z));
        };
        for (std::size_t t = 0; t < ntri; ++t)
            forCells(t, [&](std::size_t ci) { ++count[ci + 1]; });
        for (std::size_t i = 0; i < ncell; ++i)
            count[i + 1] += count[i];
        c.start = count;
        c.items.resize(count[ncell]);
        std::vector<unsigned int> fill(count.begin(), count.end() - 1);
        for (std::size_t t = 0; t < ntri; ++t)
            forCells(t, [&](std::size_t ci) { c.items[fill[ci]++] = static_cast<unsigned int>(t); });
        c.buildUs = contactCpuMicros() - buildStart;
        return &c;
    }

    namespace
    {
        // true when triangle t (bounding sphere) cannot come closer to p than sqrt(best2)
        inline bool sphereFar(const osg::Vec4f& sph, const osg::Vec3f& p, float best2)
        {
            const osg::Vec3f d = p - osg::Vec3f(sph.x(), sph.y(), sph.z());
            const float dl = d.length() - sph.w();
            return dl > 0.f && dl * dl >= best2;
        }
    }

    // Self contact solve, once per skeleton and frame, over the welded union of all its pillow receivers.
    // 1. every receiver is skinned for this frame (the first one culled drives the solve);
    // 2. contact: each union vertex near an arm finds the closest arm surface that FACES it (arm normal . body
    //    normal < -facing; the far side of a finger never counts), signed distance sd -> required push t along the
    //    bisector of the body's inward normal and the arm normal (Huber-like soft band around sd = margin);
    //    phase A = contact band around every arm triangle, phase B = flood inwards for skin deeper than the band,
    //    then up to two re-measure / correct passes;
    // 3. pillow: a membrane solve over "spread" rings around the contacts: contact vertices must keep their push
    //    along their direction, the ring beyond is held at zero, everything between relaxes (Jacobi) into a smooth
    //    rounded dent - no seams between parts (they are welded), no steps, no spikes;
    // 4. each receiver gets its share; normals follow the change of the welded surface.
    void RigGeometry::applySelfContact(osg::Geometry& /*geom*/, unsigned int traversalNumber)
    {
        const auto& cfg = Settings::game();
        Skeleton& skel = *mSkeleton;
        const ContactFrameCache* cache = contactCacheFor(skel, traversalNumber);
        ContactFrameCache& U = *skel.contactCache();
        if (U.solving || U.solveFrame == traversalNumber)
            return;
        U.solveFrame = traversalNumber;
        if (!cache || cache->tri.empty())
            return;
        U.solving = true;
        const bool debug = cfg.mSelfContactDebug;
        const bool apply = cfg.mSelfContactDeform; // debug without deform: measure only
        const auto now = [debug]() { return debug ? contactCpuMicros() : 0.0; };
        const double timeStart = now();

        // 1. receivers, skinned for this frame
        std::vector<RigGeometry*> rigs;
        std::vector<osg::Geometry*> geoms;
        for (RigGeometry* r : skel.getContactReceivers())
        {
            if (r->mSkeleton != &skel || !r->mData || !r->mSourceGeometry)
                continue;
            osg::Geometry* g = r == this ? mGeometry[mCurrentBuffer].get() : r->skinIfNeeded(traversalNumber, nullptr);
            if (!g || r->mLastFrameNumber != traversalNumber)
                continue; // not re-skinned this frame (frozen): its buffer already holds a solved result
            rigs.push_back(r);
            geoms.push_back(g);
        }
        const double tSkin = now() - timeStart; // skinning the other receivers: engine work, not the pillow's
        // union topology (welded by bind position) when the receiver set changed
        bool same = U.unionRigs.size() == rigs.size();
        for (std::size_t i = 0; same && i < rigs.size(); ++i)
            same = U.unionRigs[i] == rigs[i];
        if (!same)
        {
            U.prevD.clear();
            U.lastFinalD.clear();
            U.unionRigs.assign(rigs.begin(), rigs.end());
            U.unionBase.assign(rigs.size() + 1, 0);
            for (std::size_t i = 0; i < rigs.size(); ++i)
            {
                const osg::Vec3Array* src = static_cast<const osg::Vec3Array*>(rigs[i]->mSourceGeometry->getVertexArray());
                U.unionBase[i + 1] = U.unionBase[i] + (src ? src->size() : 0);
            }
            const std::size_t nv = U.unionBase.back();
            U.weldOf.assign(nv, 0);
            U.rigOf.assign(nv, 0);
            std::unordered_map<std::uint64_t, unsigned int> byPos;
            const auto key = [](const osg::Vec3f& p) {
                const auto q = [](float f) {
                    return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::lround(f * 1000.f)) & 0x1fffff);
                };
                return (q(p.x()) << 42) | (q(p.y()) << 21) | q(p.z());
            };
            std::vector<std::uint8_t> maskOfVertex(nv, 3u);
            for (std::size_t i = 0; i < rigs.size(); ++i)
            {
                const osg::Vec3Array* src = static_cast<const osg::Vec3Array*>(rigs[i]->mSourceGeometry->getVertexArray());
                const std::vector<std::uint8_t>& vm = rigs[i]->contactVertexMask();
                for (std::size_t v = 0; src && v < src->size(); ++v)
                {
                    const std::size_t u = U.unionBase[i] + v;
                    U.rigOf[u] = static_cast<std::uint16_t>(i);
                    auto [it, inserted] = byPos.emplace(key((*src)[v]), static_cast<unsigned int>(byPos.size()));
                    U.weldOf[u] = it->second;
                    maskOfVertex[u] = v < vm.size() ? vm[v] : 3u;
                }
            }
            const std::size_t nw = byPos.size();
            U.weldNb.assign(nw, {});
            U.weldVerts.assign(nw, {});
            U.weldTris.assign(nw, {});
            U.weldMask.assign(nw, 0);
            for (std::size_t u = 0; u < nv; ++u)
            {
                U.weldVerts[U.weldOf[u]].push_back(static_cast<unsigned int>(u));
                U.weldMask[U.weldOf[u]] |= maskOfVertex[u];
            }
            U.weldRep.assign(nw, 0);
            for (std::size_t w = 0; w < nw; ++w)
                if (!U.weldVerts[w].empty())
                    U.weldRep[w] = U.weldVerts[w].front();
            U.unionTris.clear();
            for (std::size_t i = 0; i < rigs.size(); ++i)
            {
                const std::vector<unsigned int>& tris = rigs[i]->contactTriangles();
                const std::size_t n = U.unionBase[i + 1] - U.unionBase[i];
                for (std::size_t t = 0; t + 2 < tris.size(); t += 3)
                {
                    if (tris[t] >= n || tris[t + 1] >= n || tris[t + 2] >= n)
                        continue;
                    for (int k = 0; k < 3; ++k)
                        U.unionTris.push_back(static_cast<unsigned int>(U.unionBase[i] + tris[t + k]));
                }
            }
            {
                std::unordered_map<std::uint64_t, int> edgeUse;
                for (std::size_t t = 0; t < U.unionTris.size() / 3; ++t)
                    for (int k = 0; k < 3; ++k)
                    {
                        unsigned int a = U.weldOf[U.unionTris[t * 3 + k]], b = U.weldOf[U.unionTris[t * 3 + (k + 1) % 3]];
                        if (a > b)
                            std::swap(a, b);
                        ++edgeUse[(static_cast<std::uint64_t>(a) << 32) | b];
                    }
                U.weldBoundary.assign(nw, 0);
                for (const auto& [e, n] : edgeUse)
                    if (n == 1)
                    {
                        U.weldBoundary[static_cast<unsigned int>(e >> 32)] = 1;
                        U.weldBoundary[static_cast<unsigned int>(e & 0xffffffffu)] = 1;
                    }
            }
            for (std::size_t t = 0; t < U.unionTris.size() / 3; ++t)
            {
                unsigned int w[3];
                for (int k = 0; k < 3; ++k)
                    w[k] = U.weldOf[U.unionTris[t * 3 + k]];
                for (int k = 0; k < 3; ++k)
                {
                    U.weldTris[w[k]].push_back(static_cast<unsigned int>(t));
                    for (int j = 0; j < 3; ++j)
                        if (j != k && std::find(U.weldNb[w[k]].begin(), U.weldNb[w[k]].end(), w[j]) == U.weldNb[w[k]].end())
                            U.weldNb[w[k]].push_back(w[j]);
                }
            }
        }
        const std::size_t nw = U.weldVerts.size();
        if (nw == 0)
        {
            U.solving = false;
            return;
        }
        std::vector<osg::Matrixf> toSkel(rigs.size()), toOut(rigs.size());
        std::vector<osg::Vec3Array*> pos(rigs.size()), nor(rigs.size());
        for (std::size_t i = 0; i < rigs.size(); ++i)
        {
            toOut[i] = rigs[i]->mLastTransform;
            toSkel[i] = osg::Matrixf::inverse(toOut[i]);
            pos[i] = static_cast<osg::Vec3Array*>(geoms[i]->getVertexArray());
            nor[i] = static_cast<osg::Vec3Array*>(geoms[i]->getNormalArray());
        }
        const auto local = [&](unsigned int u) { return u - static_cast<unsigned int>(U.unionBase[U.rigOf[u]]); };
        const auto skelPos = [&](unsigned int u) {
            const std::uint16_t r = U.rigOf[u];
            return toSkel[r].preMult((*pos[r])[local(u)]);
        };

        const float soft = cfg.mSelfContactSoftness, margin = cfg.mSelfContactMargin, maxPush = cfg.mSelfContactMaxPush;
        const float maxDepth = cfg.mSelfContactMaxDepth, facing = cfg.mSelfContactFacing;
        const float reach = margin + soft;

        // signed distance of p to the nearest arm surface facing normal nb within radius (shell search)
        // hint: a triangle found earlier for this vertex (or -1); its distance bounds the search (in/out)
        const auto facingSd = [&](const osg::Vec3f& p, const osg::Vec3f& nb, std::uint8_t mask, float radius, float& sd,
                                  osg::Vec3f& naOut, int& hint) -> bool {
            float best = radius * radius;
            bool found = false;
            const auto tryTri = [&](unsigned int t) {
                const unsigned int ia = cache->tri[t * 3], ib = cache->tri[t * 3 + 1], ic = cache->tri[t * 3 + 2];
                float u, v, ww;
                const osg::Vec3f q = closestOnTriangle(p, cache->v[ia], cache->v[ib], cache->v[ic], u, v, ww);
                const float d2 = (p - q).length2();
                if (d2 >= best)
                    return;
                osg::Vec3f na = cache->n[ia] * u + cache->n[ib] * v + cache->n[ic] * ww;
                if (!(na.length2() > 1e-8f))
                    return;
                na.normalize();
                if (!(na * nb < -facing))
                    return;
                best = d2;
                sd = (p - q) * na;
                naOut = na;
                hint = static_cast<int>(t);
                found = true;
            };
            if (hint >= 0 && !(mask & (1u << cache->side[hint])))
                tryTri(static_cast<unsigned int>(hint));
            const int reachCells = static_cast<int>(std::ceil(std::sqrt(best) / cache->cell));
            const int gx = cache->cellOf(p.x(), 0), gy = cache->cellOf(p.y(), 1), gz = cache->cellOf(p.z(), 2);
            for (int r = 0; r <= reachCells; ++r)
            {
                for (int z = gz - r; z <= gz + r; ++z)
                    for (int y = gy - r; y <= gy + r; ++y)
                        for (int x = gx - r; x <= gx + r; ++x)
                        {
                            if (std::max({ std::abs(x - gx), std::abs(y - gy), std::abs(z - gz) }) != r)
                                continue;
                            if (x < 0 || y < 0 || z < 0 || x >= cache->dim[0] || y >= cache->dim[1] || z >= cache->dim[2])
                                continue;
                            const std::size_t ci = cache->index(x, y, z);
                            for (unsigned int k = cache->start[ci]; k < cache->start[ci + 1]; ++k)
                            {
                                const unsigned int t = cache->items[k];
                                if (mask & (1u << cache->side[t]))
                                    continue;
                                if (sphereFar(cache->sphere[t], p, best))
                                    continue;
                                tryTri(t);
                            }
                        }
                if (found && std::sqrt(best) <= r * cache->cell)
                    break;
            }
            return found;
        };

        // 4 (used by the reuse path too). apply to every copy of every moved weld; normals follow the welded surface
        const auto applyD = [&](const std::vector<unsigned int>& region, const std::vector<osg::Vec3f>& d) -> float {
        float worst = 0.f;
        // 4. apply to every copy of every moved weld; normals follow the welded surface's change
        std::vector<std::uint8_t> rigTouched(rigs.size(), 0);
        if (apply)
        {
            for (unsigned int w : region)
            {
                if (d[w].length2() < 1e-10f)
                    continue;
                worst = std::max(worst, d[w].length());
                for (unsigned int u : U.weldVerts[w])
                {
                    const std::uint16_t r = U.rigOf[u];
                    const unsigned int lv = local(u);
                    if (lv < pos[r]->size())
                    {
                        (*pos[r])[lv] += osg::Matrixf::transform3x3(d[w], toOut[r]);
                        rigTouched[r] = 1;
                    }
                }
            }
            if (cfg.mSelfContactNormals)
            {
                // welded copies share one skinned position: transform each weld once
                std::vector<osg::Vec3f> afterW(nw);
                std::vector<std::uint8_t> haveW(nw, 0);
                const auto after = [&](unsigned int u) -> const osg::Vec3f& {
                    const unsigned int w = U.weldOf[u];
                    if (!haveW[w])
                    {
                        afterW[w] = skelPos(U.weldRep[w]);
                        haveW[w] = 1;
                    }
                    return afterW[w];
                };
                const auto before = [&](unsigned int u) { return after(u) - d[U.weldOf[u]]; };
                for (unsigned int w : region)
                {
                    if (d[w].length2() < 1e-10f)
                        continue;
                    osg::Vec3f nb, na;
                    for (unsigned int t : U.weldTris[w])
                    {
                        const unsigned int a = U.unionTris[t * 3], b = U.unionTris[t * 3 + 1], c = U.unionTris[t * 3 + 2];
                        na += (after(b) - after(a)) ^ (after(c) - after(a));
                        nb += (before(b) - before(a)) ^ (before(c) - before(a));
                    }
                    if (na.length2() < 1e-12f || nb.length2() < 1e-12f)
                        continue;
                    na.normalize();
                    nb.normalize();
                    for (unsigned int u : U.weldVerts[w])
                    {
                        const std::uint16_t r = U.rigOf[u];
                        const unsigned int lv = local(u);
                        if (!nor[r] || lv >= nor[r]->size())
                            continue;
                        osg::Vec3f n = (*nor[r])[lv];
                        const float len = n.length();
                        if (len <= 0.f)
                            continue;
                        // skeleton-space change of the surface normal, taken into this rig's output space
                        const osg::Vec3f delta = osg::Matrixf::transform3x3(na - nb, toOut[r]);
                        n = n / len + delta;
                        n.normalize();
                        (*nor[r])[lv] = n * len;
                    }
                }
            }
            for (std::size_t r = 0; r < rigs.size(); ++r)
                if (rigTouched[r])
                {
                    pos[r]->dirty();
                    if (nor[r])
                        nor[r]->dirty();
                    geoms[r]->osg::Drawable::dirtyGLObjects();
                }
        }
        return worst;
        };

        // near-still pose: when no arm vertex, no solved vertex and no sampled body vertex moved more than 0.2 units
        // (relative to the solved area) since the last full solve, the last result is applied again
        if (apply && U.lastFinalD.size() == nw && U.solveArm.size() == cache->v.size() && U.solvePos.size() == nw
            && traversalNumber - U.prevFrame <= 2)
        {
            // movement relative to the solved area: arm and body moving together (breathing, a swaying idle)
            // leave the dent valid, since it is a displacement
            constexpr float tol2 = 0.2f * 0.2f;
            osg::Vec3f shift;
            for (unsigned int w : U.lastRegion)
                shift += skelPos(U.weldRep[w]) - U.solvePos[w];
            if (!U.lastRegion.empty())
                shift /= static_cast<float>(U.lastRegion.size());
            bool still = true;
            for (std::size_t i = 0; still && i < cache->v.size(); ++i)
                still = (cache->v[i] - U.solveArm[i] - shift).length2() < tol2;
            for (unsigned int w = 0; still && w < nw; w += 4)
                still = (skelPos(U.weldRep[w]) - U.solvePos[w] - shift).length2() < tol2;
            for (std::size_t k = 0; still && k < U.lastRegion.size(); ++k)
            {
                const unsigned int w = U.lastRegion[k];
                still = (skelPos(U.weldRep[w]) - U.solvePos[w] - shift).length2() < tol2;
            }
            if (!still && debug)
            {
                static unsigned int why = 0;
                if (++why % 60 == 1)
                {
                    float arm = 0.f, body = 0.f;
                    for (std::size_t i = 0; i < cache->v.size(); ++i)
                        arm = std::max(arm, (cache->v[i] - U.solveArm[i] - shift).length());
                    for (unsigned int w : U.lastRegion)
                        body = std::max(body, (skelPos(U.weldRep[w]) - U.solvePos[w] - shift).length());
                    Log(Debug::Warning) << "Self contact: re-solve, moved since the last solve: arm " << arm
                                        << ", contact area " << body << ", frames " << traversalNumber - U.prevFrame;
                }
            }
            if (still)
            {
                applyD(U.lastRegion, U.lastFinalD);
                U.prevFrame = traversalNumber;
                U.solving = false;
                if (debug)
                {
                    static unsigned int reused = 0;
                    if (++reused % 60 == 1)
                        Log(Debug::Warning) << "Self contact: reused the last solve (pose still), " << now() - timeStart - tSkin
                                            << " us cpu (+ receiver skinning " << tSkin << ")";
                }
                return;
            }
        }

        // 2. candidates (weld ids) inside the colliders' reach box, skeleton space
        struct Cand
        {
            unsigned int weld;
            std::uint8_t mask;
            osg::Vec3f p, nb;
            float best;
            osg::Vec3f q, n;
            int tri;
        };
        std::vector<Cand> cand;
        std::vector<int> candOf(nw, -1);
        osg::BoundingBoxf candBox;
        // per receiver: the collider box in its own output space, so most vertices are rejected before any transform
        std::vector<osg::BoundingBoxf> boxOut(rigs.size());
        for (std::size_t i = 0; i < rigs.size(); ++i)
            for (int c = 0; c < 8; ++c)
                boxOut[i].expandBy(toOut[i].preMult(cache->box.corner(c)));
        for (unsigned int w = 0; w < nw; ++w)
        {
            if (U.weldMask[w] == 3u || U.weldBoundary[w])
                continue;
            const unsigned int u = U.weldRep[w];
            const std::uint16_t r = U.rigOf[u];
            const osg::Vec3f& po = (*pos[r])[u - U.unionBase[r]];
            if (!boxOut[r].contains(po))
                continue;
            const osg::Vec3f p = toSkel[r].preMult(po);
            if (!cache->box.contains(p))
                continue;
            osg::Vec3f nb = nor[r] && local(u) < nor[r]->size()
                ? osg::Matrixf::transform3x3((*nor[r])[local(u)], toSkel[r])
                : osg::Vec3f();
            nb.normalize();
            candOf[w] = static_cast<int>(cand.size());
            cand.push_back({ w, U.weldMask[w], p, nb, std::numeric_limits<float>::max(), osg::Vec3f(), osg::Vec3f(), -1 });
            candBox.expandBy(p);
        }
        const double tCand = now() - timeStart;
        double tA = 0, tB = 0, tFix = 0, tSolve = 0, tApply = 0, tMark = now();

        std::vector<osg::Vec3f> needDir(nw);
        std::vector<float> needT(nw, 0.f);
        std::vector<std::uint8_t> contact(nw, 0);
        std::vector<unsigned int> contacts;
        std::size_t insideBefore = 0, insideAfter = 0;
        if (!cand.empty())
        {
            // phase A: candidate CSR grid; each arm triangle updates the candidates within the contact band
            const float E = reach, E2 = E * E;
            const float cs = std::max(1.5f, E);
            int dim[3];
            for (int k = 0; k < 3; ++k)
                dim[k] = std::clamp(static_cast<int>(std::floor((candBox._max[k] - candBox._min[k]) / cs)) + 1, 1, 512);
            const auto cellOf = [&](float f, int k) {
                return std::clamp(static_cast<int>(std::floor((f - candBox._min[k]) / cs)), 0, dim[k] - 1);
            };
            const std::size_t ncell = static_cast<std::size_t>(dim[0]) * dim[1] * dim[2];
            const auto index = [&](int x, int y, int z) { return (static_cast<std::size_t>(z) * dim[1] + y) * dim[0] + x; };
            std::vector<unsigned int> start(ncell + 1, 0), items(cand.size());
            for (const Cand& c : cand)
                ++start[index(cellOf(c.p.x(), 0), cellOf(c.p.y(), 1), cellOf(c.p.z(), 2)) + 1];
            for (std::size_t i = 0; i < ncell; ++i)
                start[i + 1] += start[i];
            {
                std::vector<unsigned int> fill(start.begin(), start.end() - 1);
                for (std::size_t i = 0; i < cand.size(); ++i)
                    items[fill[index(cellOf(cand[i].p.x(), 0), cellOf(cand[i].p.y(), 1), cellOf(cand[i].p.z(), 2))]++]
                        = static_cast<unsigned int>(i);
            }
            const std::size_t ntri = cache->tri.size() / 3;
            for (std::size_t t = 0; t < ntri; ++t)
            {
                const osg::Vec3f& a = cache->v[cache->tri[t * 3]];
                const osg::Vec3f& b = cache->v[cache->tri[t * 3 + 1]];
                const osg::Vec3f& c = cache->v[cache->tri[t * 3 + 2]];
                const float minx = std::min({ a.x(), b.x(), c.x() }) - E, maxx = std::max({ a.x(), b.x(), c.x() }) + E;
                const float miny = std::min({ a.y(), b.y(), c.y() }) - E, maxy = std::max({ a.y(), b.y(), c.y() }) + E;
                const float minz = std::min({ a.z(), b.z(), c.z() }) - E, maxz = std::max({ a.z(), b.z(), c.z() }) + E;
                if (maxx < candBox.xMin() || minx > candBox.xMax() || maxy < candBox.yMin() || miny > candBox.yMax()
                    || maxz < candBox.zMin() || minz > candBox.zMax())
                    continue;
                const std::uint8_t sideBit = static_cast<std::uint8_t>(1u << cache->side[t]);
                const unsigned int ia = cache->tri[t * 3], ib = cache->tri[t * 3 + 1], ic = cache->tri[t * 3 + 2];
                for (int z = cellOf(minz, 2); z <= cellOf(maxz, 2); ++z)
                    for (int y = cellOf(miny, 1); y <= cellOf(maxy, 1); ++y)
                        for (int x = cellOf(minx, 0); x <= cellOf(maxx, 0); ++x)
                        {
                            const std::size_t ci = index(x, y, z);
                            for (unsigned int k = start[ci]; k < start[ci + 1]; ++k)
                            {
                                Cand& cd = cand[items[k]];
                                if (cd.mask & sideBit)
                                    continue;
                                if (sphereFar(cache->sphere[t], cd.p, std::min(cd.best, E2)))
                                    continue;
                                float u, v, ww;
                                const osg::Vec3f q = closestOnTriangle(cd.p, a, b, c, u, v, ww);
                                const float d2 = (cd.p - q).length2();
                                if (d2 >= cd.best || d2 > E2)
                                    continue;
                                osg::Vec3f na = cache->n[ia] * u + cache->n[ib] * v + cache->n[ic] * ww;
                                if (na.length2() < 1e-8f)
                                    na = (b - a) ^ (c - a);
                                if (!(na.length2() > 1e-12f)) // degenerate triangle: no usable normal (also NaN)
                                    continue;
                                na.normalize();
                                if (!(na * cd.nb < -facing))
                                    continue;
                                cd.best = d2;
                                cd.q = q;
                                cd.n = na;
                                cd.tri = static_cast<int>(t);
                            }
                        }
            }
            tA = now() - tMark;
            tMark = now();
            // phase B: flood inwards from vertices more than half the band deep; targeted facing queries
            {
                const float floodDepth = reach * 0.5f;
                const auto deepInside = [&](const Cand& cd) {
                    return cd.best != std::numeric_limits<float>::max() && (cd.p - cd.q) * cd.n < -floodDepth;
                };
                std::vector<unsigned int> queue;
                std::vector<std::uint8_t> queued(cand.size(), 0);
                for (std::size_t i = 0; i < cand.size(); ++i)
                    if (deepInside(cand[i]))
                    {
                        queue.push_back(static_cast<unsigned int>(i));
                        queued[i] = 1;
                    }
                for (std::size_t head = 0; head < queue.size() && head < 20000; ++head)
                {
                    const unsigned int from = cand[queue[head]].weld;
                    for (unsigned int nbw : U.weldNb[from])
                    {
                        const int ci = candOf[nbw];
                        if (ci < 0 || queued[ci])
                            continue;
                        queued[ci] = 1;
                        Cand& cd = cand[ci];
                        if (cd.best == std::numeric_limits<float>::max())
                        {
                            float sd;
                            osg::Vec3f na;
                            // warm start from the neighbour it was flooded from
                            int hint = cand[queue[head]].tri;
                            if (facingSd(cd.p, cd.nb, cd.mask, maxDepth, sd, na, hint))
                            {
                                // facingSd returns the signed distance; rebuild q for the record
                                cd.n = na;
                                cd.q = cd.p - na * sd;
                                cd.best = sd * sd;
                                cd.tri = hint;
                            }
                        }
                        if (deepInside(cd))
                            queue.push_back(static_cast<unsigned int>(ci));
                    }
                }
            }
            tB = now() - tMark;
            tMark = now();
            // required push per contact vertex (skeleton space)
            for (const Cand& cd : cand)
            {
                if (cd.best == std::numeric_limits<float>::max())
                    continue;
                const float dist = std::sqrt(cd.best);
                const float sd = (cd.p - cd.q) * cd.n >= 0.f ? dist : -dist;
                if (sd >= margin + soft || sd < -maxDepth)
                    continue;
                const float f = sd <= margin - soft ? margin - sd : (margin + soft - sd) * (margin + soft - sd) / (4.f * soft);
                osg::Vec3f dir = cd.nb.length2() > 0.5f ? (cd.n - cd.nb) : cd.n;
                if (dir.length2() < 1e-6f)
                    dir = cd.n;
                dir.normalize();
                if (sd < 0.f)
                    ++insideBefore;
                const float tneed = std::min(f / std::max(dir * cd.n, 0.5f), maxPush);
                if (!std::isfinite(tneed) || !std::isfinite(dir.x()) || !std::isfinite(dir.y()) || !std::isfinite(dir.z()))
                    continue;
                needDir[cd.weld] = dir;
                needT[cd.weld] = tneed;
                contact[cd.weld] = 1;
                contacts.push_back(cd.weld);
            }
            // re-measure / correct: after the move, any vertex still inside a facing surface needs more
            for (int pass = 0; pass < 1; ++pass)
            {
                int fixedN = 0;
                for (unsigned int w : contacts)
                {
                    Cand& cd = cand[candOf[w]];
                    const osg::Vec3f p = cd.p + needDir[w] * needT[w];
                    float sd;
                    osg::Vec3f na;
                    if (!facingSd(p, cd.nb, cd.mask, reach + 2.5f, sd, na, cd.tri) || sd >= margin * 0.5f)
                        continue;
                    const float c = std::max(needDir[w] * na, 0.3f);
                    needT[w] = std::min(needT[w] + (margin - sd) / c, maxPush);
                    ++fixedN;
                }
                if (fixedN == 0)
                    break;
            }
            tFix = now() - tMark;
        }
        if (contacts.empty())
        {
            if (debug)
            {
                static unsigned int quiet = 0;
                if (++quiet % 240 == 1)
                    Log(Debug::Warning) << "Self contact: " << rigs.size() << " receivers, no contact";
            }
            U.lastFinalD.clear(); // nothing to reuse
            U.solving = false;
            return;
        }
        tMark = now();

        // 3. pillow membrane: region = contacts + "spread" rings; ring beyond held at 0; Jacobi relaxation with the
        // contact constraints (displacement . dir >= t) re-imposed after every sweep
        const int rings = cfg.mSelfContactSpread;
        std::vector<int> ring(nw, -1);
        std::vector<float> depthNear(nw, 0.f); // push of the nearest contact, carried outwards ring by ring
        std::vector<unsigned int> region = contacts;
        for (unsigned int w : contacts)
        {
            ring[w] = 0;
            depthNear[w] = needT[w];
        }
        {
            std::vector<unsigned int> frontier = contacts;
            for (int r = 1; r <= rings && !frontier.empty(); ++r)
            {
                std::vector<unsigned int> next;
                for (unsigned int w : frontier)
                    for (unsigned int nbw : U.weldNb[w])
                    {
                        if (ring[nbw] < 0 && U.weldMask[nbw] != 3u && !U.weldBoundary[nbw])
                        {
                            ring[nbw] = r;
                            next.push_back(nbw);
                        }
                        if (ring[nbw] == r)
                            depthNear[nbw] = std::max(depthNear[nbw], depthNear[w]);
                    }
                region.insert(region.end(), next.begin(), next.end());
                frontier.swap(next);
            }
        }
        std::vector<osg::Vec3f> d(nw);
        // warm start from the previous frame's solution: an animated pose changes little per frame, so the sweeps
        // settle in a few iterations instead of the full count
        if (U.prevD.size() == nw && traversalNumber - U.prevFrame <= 2)
            for (unsigned int w : region)
                d[w] = U.prevD[w];
        for (unsigned int w : contacts)
        {
            const float along = d[w] * needDir[w];
            if (along < needT[w])
                d[w] += needDir[w] * (needT[w] - along);
        }
        const int iters = cfg.mSelfContactIterations;
        // Gauss-Seidel sweeps (in place): free vertices take the mean of their neighbours (outside the region = 0),
        // contact vertices too, then re-impose their constraint
        for (int it = 0; it < iters; ++it)
        {
            float change = 0.f;
            for (unsigned int w : region)
            {
                osg::Vec3f acc;
                int k = 0;
                for (unsigned int nbw : U.weldNb[w])
                {
                    if (ring[nbw] >= 0)
                        acc += d[nbw];
                    ++k;
                }
                osg::Vec3f q = k ? acc / static_cast<float>(k) : d[w];
                if (contact[w])
                {
                    const float along = q * needDir[w];
                    if (along < needT[w])
                        q += needDir[w] * (needT[w] - along);
                }
                const float l = q.length();
                if (l > maxPush)
                    q *= maxPush / l;
                change = std::max(change, (q - d[w]).length2());
                d[w] = q;
            }
            if (change < 1e-4f) // settled to 0.01 units
                break;
        }
        // post-solve correction: the relaxation can carry a contact vertex sideways; re-measure and push straight out
        for (unsigned int w : contacts)
        {
            Cand& cd = cand[candOf[w]];
            float sd;
            osg::Vec3f na;
            if (!facingSd(cd.p + d[w], cd.nb, cd.mask, reach + 2.5f, sd, na, cd.tri) || sd >= margin * 0.5f)
                continue;
            d[w] += na * (margin - sd);
            const float l = d[w].length();
            if (l > maxPush)
                d[w] *= maxPush / l;
        }
        U.prevD.assign(nw, osg::Vec3f());
        for (unsigned int w : region)
            U.prevD[w] = d[w];
        U.prevFrame = traversalNumber;
        // pillow bulge: pressed flesh rises a little around the press (peak a couple of rings out, zero at the edge)
        if (const float bulge = cfg.mSelfContactBulge; bulge > 0.f && rings > 1)
            for (unsigned int w : region)
            {
                if (contact[w] || ring[w] <= 0)
                    continue;
                const unsigned int u = U.weldRep[w];
                const std::uint16_t r = U.rigOf[u];
                const unsigned int lv = local(u);
                if (!nor[r] || lv >= nor[r]->size())
                    continue;
                osg::Vec3f nb = osg::Matrixf::transform3x3((*nor[r])[lv], toSkel[r]);
                if (!(nb.length2() > 1e-8f))
                    continue;
                nb.normalize();
                const float x = static_cast<float>(ring[w]) / static_cast<float>(rings + 1);
                const float profile = std::sin(x * 3.14159265f) * (1.f - x * 0.5f); // rises fast, fades to 0 at the edge
                d[w] += nb * (bulge * depthNear[w] * profile);
            }
        float maxNeed = 0.f, maxD = 0.f;
        for (unsigned int w : contacts)
        {
            maxNeed = std::max(maxNeed, needT[w]);
            maxD = std::max(maxD, d[w].length());
        }
        tSolve = now() - tMark;
        double tCheck = now();
        if (debug && apply)
            for (unsigned int w : contacts)
            {
                const Cand& cd = cand[candOf[w]];
                float sd;
                osg::Vec3f na;
                int noHint = -1; // a full search: the check must not trust the warm start
                if (facingSd(cd.p + d[w], cd.nb, cd.mask, maxDepth, sd, na, noHint) && sd < -0.05f)
                    ++insideAfter;
            }
        tCheck = now() - tCheck;
        tMark = now();

        // 4. apply; remember what was solved so a near-still pose can reuse it
        if (apply)
        {
            U.solveArm = cache->v;
            U.solvePos.resize(nw);
            for (unsigned int w = 0; w < nw; w += 4)
                U.solvePos[w] = skelPos(U.weldRep[w]);
            for (unsigned int w : region)
                U.solvePos[w] = skelPos(U.weldRep[w]);
            U.lastRegion = region;
            U.lastFinalD = d;
        }
        const float worst = applyD(region, d);
        tApply = now() - tMark;
        U.solving = false;

        if (debug)
        {
            static unsigned int n = 0;
            if (++n % 60 == 1)
                Log(Debug::Warning) << (apply ? "Self contact: " : "Self contact (measure only): ") << rigs.size()
                                    << " receivers, " << cache->colliders << " colliders, " << cache->tri.size() / 3
                                    << " arm tris; inside arm before " << insideBefore << " after " << insideAfter
                                    << "; contacts " << contacts.size() << ", moved " << region.size() << ", max "
                                    << worst << " units (need max " << maxNeed << ", solved contact max " << maxD << "); " << now() - timeStart << " us cpu [cand " << cand.size() << " "
                                    << tCand - tSkin << ", skin " << tSkin << ", A " << tA << ", B " << tB << ", fix " << tFix << ", solve " << tSolve
                                    << ", apply " << tApply << ", debug check " << tCheck << "] + collider build " << cache->buildUs << " us";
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
        mSkinPoses.reset();
        if (!mData)
            mData = new InfluenceData;

        mData->mBones = std::move(bones);
    }

    void RigGeometry::setInfluences(const std::vector<BoneWeights>& influences)
    {
        mSkinPoses.reset();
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
