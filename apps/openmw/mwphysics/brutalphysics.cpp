// Bru 0.5 physics features on Kurenai's Jolt physics: held and thrown objects, prop promotion, corpse contacts,
// detached fragments and raised-shield projectile hits. The gameplay rules (grip fitting, throw speeds, damage,
// impulse sizes, ray fans) follow sunhawken/bru 0.5.2; the physics underneath is Jolt.
#include "physicssystem.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollisionDispatch.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSystem.h>

#include <osg/ComputeBoundsVisitor>
#include <osg/Geometry>
#include <osg/PositionAttitudeTransform>
#include <osg/Transform>

#include <components/debug/debuglog.hpp>
#include <components/esm3/loadarmo.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loadligh.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadweap.hpp>
#include <components/misc/convert.hpp>
#include <components/misc/mathutil.hpp>
#include <components/misc/rng.hpp>
#include <components/sceneutil/morphgeometry.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/settings/values.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/luamanager.hpp"
#include "../mwbase/soundmanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwmechanics/actorutil.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../mwmechanics/damagesourcetype.hpp"
#include "../mwmechanics/npcstats.hpp"
#include "../mwrender/actoranimation.hpp"
#include "../mwrender/animation.hpp"
#include "../mwrender/npcanimation.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/inventorystore.hpp"

#include "actor.hpp"
#include "creaturerig.hpp"
#include "dynamicobject.hpp"
#include "joltlayers.hpp"
#include "mtphysics.hpp"
#include "object.hpp"
#include "projectile.hpp"
#include "ragdoll.hpp"

namespace MWPhysics
{
    namespace
    {
        // Unscaled model-space vertices of an object's visible meshes (skinned and morphed meshes use their
        // source geometry), for grip fitting
        struct CollectUnscaledVerticesVisitor final : osg::NodeVisitor
        {
            osg::Matrixf mMatrix = osg::Matrixf::identity();
            std::vector<osg::Vec3f> mVertices;

            CollectUnscaledVerticesVisitor()
                : osg::NodeVisitor(TRAVERSE_ACTIVE_CHILDREN)
            {
            }

            void collectGeometry(const osg::Geometry* geometry)
            {
                if (!geometry)
                    return;
                const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry->getVertexArray());
                if (!vertices || vertices->empty())
                    return;
                const std::size_t step = vertices->size() > 8192 ? (vertices->size() / 8192) + 1 : 1;
                for (std::size_t v = 0; v < vertices->size() && mVertices.size() < 65536; v += step)
                    mVertices.push_back((*vertices)[v] * mMatrix);
            }

            void apply(osg::Node& node) override
            {
                if (node.getNodeMask() != 0)
                    traverse(node);
            }

            void apply(osg::Transform& transform) override
            {
                if (transform.getNodeMask() == 0)
                    return;
                const osg::Matrixf prev = mMatrix;
                osg::Matrix next(mMatrix);
                transform.computeLocalToWorldMatrix(next, this);
                mMatrix = osg::Matrixf(next);
                traverse(transform);
                mMatrix = prev;
            }

            void apply(osg::Drawable& drawable) override
            {
                if (drawable.getNodeMask() == 0)
                    return;
                if (const auto* morph = dynamic_cast<const SceneUtil::MorphGeometry*>(&drawable))
                    collectGeometry(morph->getSourceGeometry().get());
                else if (const auto* rig = dynamic_cast<const SceneUtil::RigGeometry*>(&drawable))
                    collectGeometry(rig->getSourceGeometry().get());
            }

            void apply(osg::Geometry& geometry) override
            {
                if (geometry.getNodeMask() != 0)
                    collectGeometry(&geometry);
            }
        };

        osg::BoundingBox computeChildLocalBounds(const osg::Node* baseNode)
        {
            osg::ComputeBoundsVisitor cbv;
            cbv.setTraversalMode(osg::NodeVisitor::TRAVERSE_ACTIVE_CHILDREN);
            if (const auto* group = baseNode ? baseNode->asGroup() : nullptr)
                for (unsigned i = 0; i < group->getNumChildren(); ++i)
                    if (auto* child = const_cast<osg::Node*>(group->getChild(i)); child && child->getNodeMask() != 0)
                        child->accept(cbv);
            return cbv.getBoundingBox();
        }

        std::vector<osg::Vec3f> collectObjectVertices(const osg::Node* baseNode)
        {
            CollectUnscaledVerticesVisitor visitor;
            if (const auto* group = baseNode ? baseNode->asGroup() : nullptr)
                for (unsigned i = 0; i < group->getNumChildren(); ++i)
                    if (auto* child = const_cast<osg::Node*>(group->getChild(i)); child && child->getNodeMask() != 0)
                        child->accept(visitor);
            if (visitor.mVertices.size() < 4 && baseNode)
            {
                const osg::BoundingBox bb = computeChildLocalBounds(baseNode);
                if (bb.valid())
                {
                    visitor.mVertices.clear();
                    for (unsigned c = 0; c < 8; ++c)
                        visitor.mVertices.push_back(bb.corner(c));
                }
            }
            return visitor.mVertices;
        }

        // Ragdoll fragment id -> the bit mask used to skip a held fragment in corpse impulses
        unsigned heldFragmentMask(unsigned heldFragment)
        {
            return heldFragment;
        }

        constexpr JPH::ObjectLayer sHeldStaticMask = Layers::WORLD | Layers::DOOR | Layers::HEIGHTMAP | Layers::CAMERA_ONLY;

        // Object layer filter for "static world only" queries
        class StaticLayerFilter final : public JPH::ObjectLayerFilter
        {
        public:
            bool ShouldCollide(JPH::ObjectLayer layer) const override { return (layer & sHeldStaticMask) != 0; }
        };

        class IgnoreBodiesFilter final : public JPH::BodyFilter
        {
        public:
            std::vector<JPH::BodyID> mIgnored;
            bool ShouldCollide(const JPH::BodyID& id) const override
            {
                return std::find(mIgnored.begin(), mIgnored.end(), id) == mIgnored.end();
            }
        };

        osg::Matrixf bodyMatrix(const JPH::BodyInterface& bi, JPH::BodyID id)
        {
            JPH::RVec3 p;
            JPH::Quat q;
            bi.GetPositionAndRotation(id, p, q);
            return osg::Matrixf::rotate(Misc::Convert::toOsg(q)) * osg::Matrixf::translate(Misc::Convert::toOsg(p));
        }

        bool finiteVec(const osg::Vec3f& v)
        {
            return std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z());
        }
    }

    // ---- props ----------------------------------------------------------------------------------------------

    float PhysicsSystem::getDynamicMass(const MWWorld::ConstPtr& ptr) const
    {
        if (const auto found = mDynamicObjects.find(ptr.mRef); found != mDynamicObjects.end())
            return found->second->getMass();
        return 0.f;
    }

    void PhysicsSystem::applyObjectImpulse(const MWWorld::Ptr& ptr, const osg::Vec3f& impulse, float mass,
        const std::optional<osg::Vec3f>& contactOrigin)
    {
        applyObjectImpulseImpl(ptr, impulse, mass);
        if (!contactOrigin || !finiteVec(*contactOrigin))
            return;
        const auto found = mDynamicObjects.find(ptr.mRef);
        if (found == mDynamicObjects.end() || found->second->getPhysicsBody().IsInvalid())
            return;
        // An off-centre blow also spins the item (the struck edge leads)
        auto& bi = mTaskScheduler->getBodyInterface();
        const JPH::BodyID body = found->second->getPhysicsBody();
        const osg::Vec3f center = Misc::Convert::toOsg(bi.GetCenterOfMassPosition(body));
        osg::Vec3f torque = (*contactOrigin - center) ^ impulse;
        if (finiteVec(torque) && torque.length2() > 1e-6f)
        {
            if (torque.length() > impulse.length() * 30.f)
                torque *= impulse.length() * 30.f / torque.length();
            bi.AddAngularImpulse(body, Misc::Convert::toJolt<JPH::Vec3>(torque));
        }
    }

    bool PhysicsSystem::canHoldObject(const MWWorld::ConstPtr& ptr) const
    {
        if (ptr.isEmpty() || !ptr.isInCell() || !ptr.getRefData().isEnabled() || ptr.getClass().isActor())
            return false;
        const unsigned int type = ptr.getType();
        bool validType = type == ESM::REC_MISC || type == ESM::REC_ALCH || type == ESM::REC_INGR
            || type == ESM::REC_BOOK || type == ESM::REC_APPA || type == ESM::REC_CLOT || type == ESM::REC_ARMO
            || type == ESM::REC_WEAP || type == ESM::REC_LOCK || type == ESM::REC_PROB || type == ESM::REC_REPA;
        if (type == ESM::REC_LIGH)
            validType = (ptr.get<ESM::Light>()->mBase->mData.mFlags & ESM::Light::Carry) != 0;
        if (!validType)
            return false;
        const float weight = ptr.getClass().getWeight(ptr);
        if (!std::isfinite(weight) || weight > 150.f)
            return false;
        const osg::BoundingBox bb = computeChildLocalBounds(ptr.getRefData().getBaseNode());
        if (!bb.valid())
            return false;
        const float radius = bb.radius() * std::max(0.1f, ptr.getCellRef().getScale());
        return std::isfinite(radius) && radius <= 110.f;
    }

    bool PhysicsSystem::promoteSleepingProp(const MWWorld::Ptr& ptr)
    {
        if (!(Settings::game().mBrutalDynamicProps || Settings::game().mBrutalObjectGrab) || !canHoldObject(ptr))
            return false;
        if (mDynamicObjects.contains(ptr.mRef))
            return true;
        const float mass = std::clamp(std::max(0.f, ptr.getClass().getWeight(ptr)) * .5f, .25f, 50.f);
        try
        {
            // A zero impulse promotes the static item to a Jolt dynamic body without moving it
            applyObjectImpulseImpl(ptr, osg::Vec3f(), mass);
        }
        catch (const std::exception& e)
        {
            Log(Debug::Verbose) << "Prop promotion skipped for " << ptr.getCellRef().getRefId() << ": " << e.what();
            return false;
        }
        return mDynamicObjects.contains(ptr.mRef);
    }

    bool PhysicsSystem::wakeDynamicProp(const MWWorld::Ptr& ptr)
    {
        const auto found = mDynamicObjects.find(ptr.mRef);
        if (found == mDynamicObjects.end())
            return false;
        found->second->activate();
        return true;
    }

    std::vector<std::pair<osg::Vec3f, osg::Vec3f>> PhysicsSystem::getDynamicPropPromotionBoxes(float dt) const
    {
        // Boxes swept by awake dynamic bodies this frame: untouched items inside them become dynamic too, so a
        // rolling crate or a thrown bottle knocks them over
        std::vector<std::pair<osg::Vec3f, osg::Vec3f>> boxes;
        const auto& locks = mTaskScheduler->getBodyLockInterface();
        const auto add = [&](JPH::BodyID id) {
            JPH::BodyLockRead lock(locks, id);
            if (!lock.Succeeded() || !lock.GetBody().IsActive())
                return;
            const JPH::Body& body = lock.GetBody();
            const JPH::Vec3 velocity = body.GetLinearVelocity();
            if (velocity.LengthSq() < 25.f)
                return;
            JPH::AABox box = body.GetWorldSpaceBounds();
            box.Encapsulate(box.mMin + velocity * dt);
            box.Encapsulate(box.mMax + velocity * dt);
            box.ExpandBy(JPH::Vec3::sReplicate(4.f));
            boxes.emplace_back(Misc::Convert::toOsg(box.mMin), Misc::Convert::toOsg(box.mMax));
        };
        for (const auto& [ref, object] : mDynamicObjects)
            if (object && !object->getPhysicsBody().IsInvalid())
                add(object->getPhysicsBody());
        for (const auto& [ref, ragdoll] : mBrutalRagdolls)
            if (ragdoll)
                for (JPH::BodyID id : ragdoll->getCollisionBodies())
                    add(id);
        return boxes;
    }

    std::vector<DynamicObjectImpact> PhysicsSystem::takeDynamicImpacts()
    {
        return std::exchange(mDynamicImpacts, {});
    }

    // ---- held objects --------------------------------------------------------------------------------------

    bool PhysicsSystem::hasHeldObject() const
    {
        return !mHeldObject.isEmpty() && !mHeldBodies.empty();
    }

    MWWorld::Ptr PhysicsSystem::getHeldObject() const
    {
        return hasHeldObject() ? mHeldObject : MWWorld::Ptr();
    }

    bool PhysicsSystem::holdObject(
        const MWWorld::Ptr& ptr, const MWWorld::Ptr& holder, HeldObjectInfo* info, unsigned fragment)
    {
        if (!Settings::game().mBrutalObjectGrab || hasHeldObject())
            return false;
        mTaskScheduler->syncSimulation();
        auto& bi = mTaskScheduler->getBodyInterface();
        const auto beginHold = [&](const std::vector<JPH::BodyID>& bodies) {
            mHeldBodies.clear();
            if (bodies.empty())
                return;
            const osg::Matrixf rootInverse = osg::Matrixf::inverse(bodyMatrix(bi, bodies.front()));
            for (JPH::BodyID id : bodies)
            {
                HeldBody held;
                held.body = id;
                held.relative = bodyMatrix(bi, id) * rootInverse;
                held.layer = bi.GetObjectLayer(id);
                held.motion = bi.GetMotionType(id);
                // While held: kinematic, and only meets static geometry (never shoves the holder or NPCs)
                bi.SetMotionType(id, JPH::EMotionType::Kinematic, JPH::EActivation::Activate);
                bi.SetObjectLayer(id, Layers::DEBRIS);
                bi.SetLinearAndAngularVelocity(id, JPH::Vec3::sZero(), JPH::Vec3::sZero());
                mHeldBodies.push_back(held);
            }
        };

        if (fragment)
        {
            const auto found = mBrutalRagdolls.find(ptr.mRef);
            if (found == mBrutalRagdolls.end() || !found->second)
                return false;
            const Ragdoll& ragdoll = *found->second;
            float fragMass = 0.f, fragMaxExtent = 0.f;
            if (!ragdoll.canGrabDetachedFragment(fragment, &fragMass, &fragMaxExtent))
                return false;
            const auto bodies = ragdoll.detachedBodies(fragment);
            if (bodies.empty())
                return false;
            beginHold(bodies);
            mHeldPickupTransform = bodyMatrix(bi, bodies.front());
            JPH::AABox box;
            {
                const auto& locks = mTaskScheduler->getBodyLockInterface();
                const osg::Matrixf rootInverse = osg::Matrixf::inverse(mHeldPickupTransform);
                for (JPH::BodyID id : bodies)
                {
                    JPH::BodyLockRead lock(locks, id);
                    if (!lock.Succeeded())
                        continue;
                    const auto local = lock.GetBody().GetShape()->GetLocalBounds();
                    const osg::Matrixf toRoot = bodyMatrix(bi, id) * rootInverse;
                    for (int c = 0; c < 8; ++c)
                    {
                        const osg::Vec3f corner((c & 1) ? local.mMax.GetX() : local.mMin.GetX(),
                            (c & 2) ? local.mMax.GetY() : local.mMin.GetY(),
                            (c & 4) ? local.mMax.GetZ() : local.mMin.GetZ());
                        box.Encapsulate(Misc::Convert::toJolt<JPH::Vec3>(corner * toRoot));
                    }
                }
            }
            const osg::Vec3f lo = Misc::Convert::toOsg(box.mMin), hi = Misc::Convert::toOsg(box.mMax);
            mHeldObject = ptr;
            mHeldFragment = fragment;
            mHeldMass = std::max(fragMass, .5f);
            mHeldPoseReady = false;
            mHeldVelocity = {};
            mHeldCenterOffset = {};
            mHeldGrip = {};
            auto& grip = mHeldGrip;
            grip.center = grip.contact = (lo + hi) * .5f;
            grip.half = (hi - lo) * .5f;
            const bool arm = fragment == 4u || fragment == 8u;
            if (fragment == Ragdoll::HeadFragment)
            {
                // The head body defines the neck axis; the rendered head bone finds the face and crown in its frame
                const osg::Matrixf bone = ragdoll.getHeadBoneFromBody();
                grip.head = true;
                grip.headUp = osg::Matrixf::transform3x3(osg::Vec3f(1, 0, 0), bone);
                grip.headUp.normalize();
                grip.headForward = osg::Matrixf::transform3x3(osg::Vec3f(0, 1, 0), bone);
                grip.headForward -= grip.headUp * (grip.headForward * grip.headUp);
                grip.headForward.normalize();
                grip.contact -= grip.headUp * grip.half.y();
                grip.thickness = ragdoll.isCreature() ? std::clamp(grip.half[2], 3.f, 14.f) : grip.half[2];
            }
            else
            {
                // A limb is held by its length (the body's Y axis): a closed cylindrical grip
                grip.lengthAxis = 1;
                grip.depthAxis = 2;
                grip.contact = arm ? osg::Vec3f() : osg::Vec3f(0.f, -2.f, 0.f);
                grip.narrowEnd = true;
                grip.shaft = arm;
                grip.thickness
                    = ragdoll.isCreature() ? std::clamp(grip.half[2], arm ? 4.f : 5.f, 10.f) : (arm ? 4.f : 5.f);
            }
            if (ragdoll.isCreature() && (fragMass > 11.f || fragMaxExtent > 34.f))
                grip.dual = true;
            if (info)
                *info = { grip.half, mHeldMass, grip.half.length(), grip.dual };
            return true;
        }

        if (!canHoldObject(ptr) || !promoteSleepingProp(ptr))
            return false;
        auto* baseNode = ptr.getRefData().getBaseNode();
        const auto found = mDynamicObjects.find(ptr.mRef);
        if (!baseNode || found == mDynamicObjects.end() || found->second->getPhysicsBody().IsInvalid())
            return false;
        const auto vertices = collectObjectVertices(baseNode);
        const JPH::BodyID body = found->second->getPhysicsBody();
        beginHold({ body });
        const float weight = std::max(0.f, ptr.getClass().getWeight(ptr));
        const float mass = std::clamp(weight * .5f, .25f, 50.f);
        mHeldPickupTransform.makeRotate(baseNode->getAttitude());
        mHeldPickupTransform.setTrans(baseNode->getPosition());
        // Where the body centre sits relative to the item origin (in the item frame): the hand places the origin
        {
            const osg::Matrixf bodyWorld = bodyMatrix(bi, body);
            mHeldCenterOffset = bodyWorld.getTrans() * osg::Matrixf::inverse(mHeldPickupTransform);
        }
        mHeldObject = ptr;
        mHeldFragment = 0;
        mHeldMass = mass;

        // Grip fitting from the visible mesh (Bru 0.5.2): one hand on a narrow part, both hands for heavy or
        // large items; shields by the rim or their straps, long items by the shaft
        const float scale = ptr.getCellRef().getScale();
        osg::BoundingBox bounds;
        for (const auto& vertex : vertices)
            bounds.expandBy(vertex * scale);
        const osg::Vec3f half = bounds.valid() ? (bounds._max - bounds._min) * .5f : osg::Vec3f(4, 4, 4);
        const float radius = half.length();
        const bool dualGrip = weight >= 6.f || radius >= 18.f;
        mHeldPoseReady = false;
        mHeldVelocity = {};
        mHeldGrip = {};
        auto& grip = mHeldGrip;
        grip.dual = dualGrip;
        grip.shield = dualGrip && ptr.getType() == ESM::REC_ARMO
            && ptr.get<ESM::Armor>()->mBase->mData.mType == ESM::Armor::Shield;
        grip.center = bounds.valid() ? bounds.center() : osg::Vec3f();
        grip.half = half;
        grip.contact = grip.center;
        const auto largest = [&](int a, int b) { return grip.half[a] >= grip.half[b] ? a : b; };
        const auto section = [&](int axis, float fraction, float band) {
            const float along = grip.center[axis] + fraction * grip.half[axis];
            osg::BoundingBox slice;
            for (const auto& vertex : vertices)
            {
                const auto point = vertex * scale;
                if (std::abs(point[axis] - along) <= grip.half[axis] * band)
                    slice.expandBy(point);
            }
            return slice;
        };
        grip.lengthAxis = largest(largest(0, 1), 2);
        if (dualGrip)
        {
            grip.depthAxis = grip.half[0] < grip.half[1] ? 0 : 1;
            if (grip.half[2] < grip.half[grip.depthAxis])
                grip.depthAxis = 2;
            // A flat prop spans its broad horizontal axis; a long prop spans its shaft
            grip.lengthAxis = grip.depthAxis == 0 ? 1 : 0;
            const int other = 3 - grip.depthAxis - grip.lengthAxis;
            if (!grip.shield && grip.half[other] > grip.half[grip.lengthAxis] * 1.4f)
                grip.lengthAxis = other;
            const int length = grip.lengthAxis, width = 3 - length - grip.depthAxis;
            grip.span = grip.half[length];
            if (grip.shield)
            {
                float nearRim = grip.center[grip.depthAxis];
                for (const auto& vertex : vertices)
                {
                    const auto point = vertex * scale;
                    if (std::abs(point[length] - grip.center[length]) >= grip.span * .86f)
                        nearRim = std::min(nearRim, point[grip.depthAxis]);
                }
                grip.shieldDepth = grip.center[grip.depthAxis] - nearRim;
                grip.span *= .90f;
                // The vanilla rings and straps are reused by several shield meshes: only fit their grips when
                // both pieces of hardware are present
                const auto containsVertex = [&](const osg::Vec3f& sample) {
                    return std::any_of(vertices.begin(), vertices.end(),
                        [&](const auto& vertex) { return (vertex - sample).length2() < .04f; });
                };
                if (grip.depthAxis == 2 && grip.lengthAxis == 0 && containsVertex({ 3.02f, -.21f, -5.36f })
                    && containsVertex({ -11.84f, -.05f, -3.03f }))
                {
                    grip.shieldStraps = true;
                    grip.shieldGrips
                        = { osg::Vec3f(4.26f, -.21f, -4.32f) * scale, osg::Vec3f(-11.38f, .40f, -2.25f) * scale };
                    grip.shieldGripRadii = { 1.18f * scale, 1.8f * scale };
                }
            }
            // On a long prop, prefer the visibly narrower portion of its axis rather than the heavy head
            if (!grip.shield && grip.span > grip.half[width] * 1.9f)
            {
                float bestWidth = grip.half[width];
                for (const float end : { -.48f, .48f })
                {
                    const auto slice = section(length, end, .50f);
                    if (!slice.valid())
                        continue;
                    const auto size = slice._max - slice._min;
                    const float sectionWidth = std::max(size[width], size[grip.depthAxis]) * .5f;
                    if (sectionWidth < .65f || sectionWidth >= bestWidth)
                        continue;
                    bestWidth = sectionWidth;
                    grip.shaft = true;
                    grip.contact = slice.center();
                    grip.contact[length] = grip.center[length] + end * .56f * grip.half[length];
                    grip.span = std::min(grip.half[length] * .38f, 15.f);
                    grip.thickness = sectionWidth;
                }
                // Uniform shafts (staves, brooms, fishing poles): hold near the centre within arm span
                if (!grip.shaft && grip.half[length] > 18.f)
                {
                    grip.shaft = true;
                    grip.contact = grip.center;
                    grip.span = std::min(grip.half[length] * .38f, 15.f);
                    grip.thickness = std::max(.65f, std::min(grip.half[width], grip.half[grip.depthAxis]));
                }
            }
            if (grip.shaft && ptr.getType() == ESM::REC_WEAP)
            {
                const auto type = ptr.get<ESM::Weapon>()->mBase->mData.mType;
                grip.uprightShaft = type == ESM::Weapon::BluntTwoClose || type == ESM::Weapon::BluntTwoWide;
            }
        }
        else
        {
            const int axis = grip.lengthAxis;
            const int a = (axis + 1) % 3, b = (axis + 2) % 3;
            const float halfLength = grip.half[axis];
            grip.thickness = std::max(grip.half[a], grip.half[b]);
            if (halfLength > std::max(4.f, grip.thickness * 1.35f))
            {
                float bestFit = grip.thickness * .84f;
                for (const float fraction : { -.85f, -.60f, .60f, .85f })
                {
                    const float along = grip.center[axis] + fraction * halfLength;
                    const auto slice = section(axis, fraction, .25f);
                    if (!slice.valid())
                        continue;
                    const auto size = slice._max - slice._min;
                    const float width = std::max(size[a], size[b]) * .5f;
                    // Leave room either side of the palm instead of grabbing a bottle's very end
                    const float fit = width + (std::abs(fraction) > .8f ? .65f : 0.f);
                    if (width >= .65f && fit < bestFit)
                    {
                        bestFit = fit;
                        grip.contact = slice.center();
                        grip.contact[axis] = std::clamp(along, slice._min[axis], slice._max[axis]);
                        grip.thickness = width;
                        grip.narrowEnd = true;
                    }
                }
            }
            if (grip.narrowEnd)
                grip.depthAxis = a;
            else
            {
                grip.depthAxis = 2;
                grip.lengthAxis = largest(0, 1);
                const auto base = section(2, -.9f, .30f);
                if (base.valid())
                    grip.contact = base.center();
                grip.contact.z() = grip.center.z() - grip.half.z();
                grip.thickness = std::max(grip.half.x(), grip.half.y());
            }
        }
        if (info)
        {
            info->halfExtents = half;
            info->mass = mass;
            info->radius = radius;
            info->dualGrip = dualGrip;
        }
        return true;
    }

    void PhysicsSystem::placeHeldObject(const osg::Vec3f& origin, const osg::Quat& rotation, float duration)
    {
        if (mHeldBodies.empty())
            return;
        const osg::Vec3f center = origin + rotation * mHeldCenterOffset;
        if (mHeldPoseReady && duration > 0.f)
        {
            osg::Vec3f velocity = (center - mHeldLastCenter) / duration;
            const float speed = velocity.length();
            if (speed > 650.f)
                velocity *= 650.f / speed;
            const float blend = 1.f - std::exp(-duration * 40.f);
            mHeldVelocity += (velocity - mHeldVelocity) * blend;
        }
        mHeldLastCenter = center;
        mHeldPoseReady = true;
        auto& bi = mTaskScheduler->getBodyInterface();
        const osg::Matrixf pose = osg::Matrixf::rotate(rotation) * osg::Matrixf::translate(center);
        for (const auto& held : mHeldBodies)
        {
            const osg::Matrixf target = held.relative * pose;
            bi.SetPositionAndRotation(held.body, Misc::Convert::toJolt<JPH::RVec3>(target.getTrans()),
                Misc::Convert::toJolt(target.getRotate()), JPH::EActivation::DontActivate);
            bi.SetLinearAndAngularVelocity(held.body, JPH::Vec3::sZero(), JPH::Vec3::sZero());
        }
    }

    void PhysicsSystem::poseHeldFragment(MWRender::Animation& animation) const
    {
        const auto found = mBrutalRagdolls.find(mHeldObject.mRef);
        if (found == mBrutalRagdolls.end() || !found->second || !mHeldFragment)
            return;
        // The whole ragdoll pose: the held fragment's bones come from its kinematic bodies
        for (const auto& [bone, pose] : found->second->getBonePoses())
            animation.setBoneWorldMatrix(bone, pose);
    }

    float PhysicsSystem::sweepHeldObject(const osg::Vec3f& from, const osg::Vec3f& to, const osg::Quat& rotation) const
    {
        if (mHeldBodies.empty())
            return 1.f;
        const osg::Vec3f offset = rotation * mHeldCenterOffset;
        const osg::Vec3f start = from + offset, motion = to - from;
        if (motion.length2() < 1e-8f)
            return 1.f;
        auto& system = const_cast<PhysicsTaskScheduler&>(*mTaskScheduler).getPhysicsSystem();
        const auto& locks = mTaskScheduler->getBodyLockInterface();
        StaticLayerFilter layers;
        IgnoreBodiesFilter bodies;
        for (const auto& held : mHeldBodies)
            bodies.mIgnored.push_back(held.body);
        float fraction = 1.f;
        const osg::Matrixf startPose = osg::Matrixf::rotate(rotation) * osg::Matrixf::translate(start);
        for (const auto& held : mHeldBodies)
        {
            JPH::RefConst<JPH::Shape> shape;
            {
                JPH::BodyLockRead lock(locks, held.body);
                if (!lock.Succeeded())
                    continue;
                shape = lock.GetBody().GetShape();
            }
            const osg::Matrixf partStart = held.relative * startPose;
            const JPH::RMat44 transform = JPH::RMat44::sRotationTranslation(
                Misc::Convert::toJolt(partStart.getRotate()), Misc::Convert::toJolt<JPH::RVec3>(partStart.getTrans()));
            JPH::RShapeCast cast(shape, JPH::Vec3::sOne(), transform, Misc::Convert::toJolt<JPH::Vec3>(motion));
            JPH::ShapeCastSettings settings;
            settings.mBackFaceModeTriangles = JPH::EBackFaceMode::CollideWithBackFaces;
            JPH::ClosestHitCollisionCollector<JPH::CastShapeCollector> collector;
            system.GetNarrowPhaseQuery().CastShape(cast, settings, JPH::RVec3::sZero(), collector, {}, layers, bodies);
            if (collector.HadHit())
                fraction = std::min(fraction, collector.mHit.mFraction);
        }
        return fraction;
    }

    bool PhysicsSystem::heldObjectPoseClear(const osg::Vec3f& origin, const osg::Quat& rotation, const osg::Vec3f& eye) const
    {
        if (mHeldBodies.empty())
            return false;
        auto& system = const_cast<PhysicsTaskScheduler&>(*mTaskScheduler).getPhysicsSystem();
        const auto& locks = mTaskScheduler->getBodyLockInterface();
        StaticLayerFilter layers;
        IgnoreBodiesFilter bodies;
        for (const auto& held : mHeldBodies)
            bodies.mIgnored.push_back(held.body);
        const osg::Matrixf pose
            = osg::Matrixf::rotate(rotation) * osg::Matrixf::translate(origin + rotation * mHeldCenterOffset);
        const JPH::SphereShape eyeShape(6.f);
        for (const auto& held : mHeldBodies)
        {
            JPH::RefConst<JPH::Shape> shape;
            {
                JPH::BodyLockRead lock(locks, held.body);
                if (!lock.Succeeded())
                    return false;
                shape = lock.GetBody().GetShape();
            }
            const osg::Matrixf part = held.relative * pose;
            const JPH::RMat44 transform = JPH::RMat44::sRotationTranslation(
                Misc::Convert::toJolt(part.getRotate()), Misc::Convert::toJolt<JPH::RVec3>(part.getTrans()));
            JPH::CollideShapeSettings settings;
            settings.mMaxSeparationDistance = 0.f;
            JPH::AnyHitCollisionCollector<JPH::CollideShapeCollector> collector;
            // Embedded more than .1 units in walls, floors or doors: not clear
            settings.mPenetrationTolerance = .1f;
            system.GetNarrowPhaseQuery().CollideShape(shape, JPH::Vec3::sOne(), transform, settings,
                JPH::RVec3::sZero(), collector, {}, layers, bodies);
            if (collector.HadHit() && collector.mHit.mPenetrationDepth > .1f)
                return false;
            // The camera inside the item: not clear either
            const JPH::RMat44 eyeTransform = JPH::RMat44::sTranslation(Misc::Convert::toJolt<JPH::RVec3>(eye));
            JPH::AnyHitCollisionCollector<JPH::CollideShapeCollector> eyeHit;
            JPH::CollisionDispatch::sCollideShapeVsShape(&eyeShape, shape, JPH::Vec3::sOne(), JPH::Vec3::sOne(),
                eyeTransform.ToMat44(), transform.ToMat44(), JPH::SubShapeIDCreator(), JPH::SubShapeIDCreator(),
                settings, eyeHit);
            if (eyeHit.HadHit() && eyeHit.mHit.mPenetrationDepth > .1f)
                return false;
        }
        return true;
    }

    void PhysicsSystem::restoreHeldBodies(const osg::Vec3f& linear, const osg::Vec3f& angular)
    {
        auto& bi = mTaskScheduler->getBodyInterface();
        if (mHeldBodies.empty())
            return;
        const osg::Vec3f root = Misc::Convert::toOsg(bi.GetCenterOfMassPosition(mHeldBodies.front().body));
        for (const auto& held : mHeldBodies)
        {
            bi.SetObjectLayer(held.body, held.layer);
            bi.SetMotionType(held.body, held.motion, JPH::EActivation::Activate);
            if (held.motion != JPH::EMotionType::Dynamic)
                continue;
            const osg::Vec3f arm = Misc::Convert::toOsg(bi.GetCenterOfMassPosition(held.body)) - root;
            bi.SetLinearAndAngularVelocity(held.body, Misc::Convert::toJolt<JPH::Vec3>(linear + (angular ^ arm)),
                Misc::Convert::toJolt<JPH::Vec3>(angular));
        }
        mHeldBodies.clear();
    }

    bool PhysicsSystem::releaseHeldObject(const MWWorld::Ptr& holder, const osg::Vec3f& eyePos,
        const osg::Vec3f& throwDir, float throwSpeed, bool adrenaline)
    {
        if (!hasHeldObject())
        {
            clearHeldObject();
            return false;
        }
        Log(Debug::Verbose) << "Held object released: " << mHeldObject.getCellRef().getRefId() << " speed " << throwSpeed;
        mTaskScheduler->syncSimulation();
        const float mass = mHeldMass;
        osg::Vec3f aim = throwDir;
        if (aim.normalize() < 1e-4f)
            aim = osg::Vec3f(0, 1, 0);
        osg::Vec3f vel, ang;
        bool thrown = false;
        if (throwSpeed <= 0.f)
        {
            // Dropped: a light toss forward and down
            vel = aim * 30.f + osg::Vec3f(0, 0, -15.f);
            ang = osg::Vec3f(.8f, -.6f, .3f);
        }
        else
        {
            const int aimMask = Layers::WORLD | Layers::ACTOR | Layers::DOOR | Layers::HEIGHTMAP
                | Layers::DYNAMIC_WORLD | Layers::CAMERA_ONLY;
            const auto aimHit = castRay(eyePos, eyePos + aim * 2000.f, { holder, mHeldObject }, {}, aimMask);
            const osg::Vec3f aimPoint = aimHit.mHit ? aimHit.mHitPos : (eyePos + aim * 1200.f);
            osg::Vec3f launchDir = aimPoint - mHeldLastCenter;
            if ((aimPoint - eyePos).length() < 35.f || launchDir.normalize() < 1e-3f)
                launchDir = aim;
            if (adrenaline)
            {
                const float massFactor = std::clamp(1.18f - std::log10(std::max(1.f, mass)) * .12f, .88f, 1.15f);
                const float speed = std::clamp(throwSpeed * 1.45f * massFactor, 1250.f, 1750.f);
                vel = launchDir * speed + osg::Vec3f(0, 0, 18.f);
            }
            else
            {
                const float massFactor = std::clamp(1.15f - std::log10(std::max(1.f, mass)) * .25f, .68f, 1.12f);
                const float speed = std::clamp(throwSpeed * massFactor, 650.f, 1300.f);
                vel = launchDir * speed + osg::Vec3f(0, 0, 55.f);
            }
            // Keep the aimed flight predictable while transferring the actual hand motion
            const float along = mHeldVelocity * launchDir;
            vel += launchDir * std::clamp(along * .35f, -110.f, 150.f) + (mHeldVelocity - launchDir * along) * .10f;
            osg::Vec3f right = launchDir ^ osg::Vec3f(0, 0, 1);
            if (right.normalize() < 1e-4f)
                right = osg::Vec3f(1, 0, 0);
            ang = right * 8.f + launchDir * 3.f + osg::Vec3f(0, 0, -2.f);
            thrown = true;
        }
        const JPH::BodyID root = mHeldBodies.front().body;
        const osg::Vec3f start = Misc::Convert::toOsg(mTaskScheduler->getBodyInterface().GetCenterOfMassPosition(root));
        if (thrown)
        {
            // Kurenai's loose props are capped at 500 units/s; a throw may leave the hand at up to 1750
            JPH::BodyLockWrite lock(mTaskScheduler->getPhysicsSystem().GetBodyLockInterface(), root);
            if (lock.Succeeded() && lock.GetBody().GetMotionPropertiesUnchecked())
                lock.GetBody().GetMotionPropertiesUnchecked()->SetMaxLinearVelocity(2000.f);
        }
        restoreHeldBodies(vel, ang);
        if (thrown)
            mFlyingObjects.push_back({ mHeldObject, holder, root, start, vel, 0.f, mass, vel.length(), adrenaline, {} });
        clearHeldObject();
        return true;
    }

    bool PhysicsSystem::settleHeldObjectForTransition(
        const MWWorld::Ptr& holder, osg::Vec3f& outOrigin, osg::Quat& outRotation, unsigned& outFragment)
    {
        outFragment = mHeldFragment;
        if (!hasHeldObject())
        {
            clearHeldObject();
            return false;
        }
        const MWWorld::Ptr item = mHeldObject;
        const unsigned fragment = mHeldFragment;
        auto& bi = mTaskScheduler->getBodyInterface();
        const osg::Matrixf current = bodyMatrix(bi, mHeldBodies.front().body);
        const osg::Vec3f curCenter = current.getTrans();
        const osg::Quat curRot = current.getRotate();
        const Actor* holderActor = holder.isEmpty() ? nullptr : getActor(holder);
        const osg::Vec3f holderPos = holder.isEmpty() ? curCenter : holder.getRefData().getPosition().asVec3();
        const osg::Vec3f holderHalf = holderActor ? holderActor->getHalfExtents() : osg::Vec3f(16.f, 16.f, 60.f);
        const osg::Vec3f probeStart(holderPos.x(), holderPos.y(), holderPos.z() + std::max(24.f, holderHalf.z()));
        float radius = 8.f, bottomOffset = 0.f;
        if (fragment == 0 && mHeldGrip.half.length2() > 1e-4f)
        {
            radius = std::clamp(std::max(mHeldGrip.half.x(), mHeldGrip.half.y()), 4.f, 24.f);
            bottomOffset = mHeldGrip.center.z() - mHeldGrip.half.z();
        }
        else if (fragment)
            radius = std::clamp(std::max({ mHeldGrip.half.x(), mHeldGrip.half.y(), mHeldGrip.half.z() }), 6.f, 20.f);
        const int staticMask = Layers::WORLD | Layers::HEIGHTMAP | Layers::DOOR;
        osg::Vec3f dirXY(curCenter.x() - holderPos.x(), curCenter.y() - holderPos.y(), 0.f);
        float dropDist = std::min(dirXY.normalize(), 32.f);
        if (dropDist > 1e-3f)
        {
            const auto wall = castRay(probeStart, probeStart + dirXY * (dropDist + radius + 6.f), { holder, item }, {},
                staticMask);
            if (wall.mHit)
                dropDist = std::max(0.f, (wall.mHitPos - probeStart).length() - radius - 6.f);
        }
        else
            dropDist = 0.f;
        osg::Vec3f dropXY = probeStart + dirXY * dropDist;
        auto down = castRay(dropXY, dropXY - osg::Vec3f(0.f, 0.f, 500.f), { holder, item }, {}, staticMask);
        if (!down.mHit && dropDist > 1e-3f)
        {
            dropXY = probeStart;
            down = castRay(dropXY, dropXY - osg::Vec3f(0.f, 0.f, 500.f), { holder, item }, {}, staticMask);
        }
        const float floorZ = down.mHit ? down.mHitPos.z() : holderPos.z();
        if (fragment == 0)
        {
            const float yaw = Misc::toEulerAnglesZYX(curRot).z();
            outRotation = osg::Quat(yaw, osg::Vec3f(0.f, 0.f, -1.f));
            outOrigin = osg::Vec3f(dropXY.x(), dropXY.y(), floorZ - bottomOffset + 0.25f);
        }
        else
        {
            outRotation = curRot;
            outOrigin = osg::Vec3f(dropXY.x(), dropXY.y(), floorZ + radius);
        }
        placeHeldObject(outOrigin, outRotation, 0.f);
        if (fragment)
            if (auto* animation = MWBase::Environment::get().getWorld()->getAnimation(item))
                poseHeldFragment(*animation);
        restoreHeldBodies({}, {});
        clearHeldObject();
        return true;
    }

    void PhysicsSystem::clearHeldObject()
    {
        if (!mHeldBodies.empty())
            Log(Debug::Verbose) << "Held object cleared while held";
        if (!mHeldBodies.empty())
            restoreHeldBodies({}, {});
        mHeldObject = MWWorld::Ptr();
        mHeldFragment = 0;
        mHeldPoseReady = false;
        mHeldVelocity = {};
        mHeldCenterOffset = {};
        mHeldGrip = {};
    }

    std::vector<ThrownObjectHit> PhysicsSystem::takeThrownObjectHits()
    {
        return std::exchange(mThrownObjectHits, {});
    }

    void PhysicsSystem::updateFlyingObjects(float duration)
    {
        if (mFlyingObjects.empty() || duration <= 0.f)
            return;
        auto& bi = mTaskScheduler->getBodyInterface();
        for (auto it = mFlyingObjects.begin(); it != mFlyingObjects.end();)
        {
            FlyingObject& flying = *it;
            flying.age += duration;
            if (flying.body.IsInvalid() || !bi.IsAdded(flying.body) || flying.age > 4.2f)
            {
                it = mFlyingObjects.erase(it);
                continue;
            }
            const osg::Vec3f position = Misc::Convert::toOsg(bi.GetCenterOfMassPosition(flying.body));
            const osg::Vec3f velocity = Misc::Convert::toOsg(bi.GetLinearVelocity(flying.body));
            const float speed = velocity.length();
            // Actors and corpses along this frame's flight segment (never the item itself; the thrower only after
            // the first moments of flight)
            struct SegmentHit
            {
                bool mHit = false;
                osg::Vec3f mHitPos, mHitNormal;
                MWWorld::Ptr mHitObject;
            } hit;
            {
                auto& system = mTaskScheduler->getPhysicsSystem();
                IgnoreBodiesFilter bodies;
                bodies.mIgnored.push_back(flying.body);
                if (flying.age < .35f && !flying.owner.isEmpty())
                    if (const Actor* owner = getActor(flying.owner); owner && !owner->getPhysicsBody().IsInvalid())
                        bodies.mIgnored.push_back(owner->getPhysicsBody());
                class TargetLayers final : public JPH::ObjectLayerFilter
                {
                public:
                    bool ShouldCollide(JPH::ObjectLayer layer) const override
                    {
                        return (layer & (Layers::ACTOR | Layers::DYNAMIC_WORLD)) != 0;
                    }
                } layers;
                // Along the pre-step flight, half a step past where it would have been: the solver stops the item
                // at the surface it struck, so the actual end position never reaches that surface
                osg::Vec3f segment = position - flying.previous;
                if (flying.lastVelocity.length2() > 1.f)
                    segment = flying.lastVelocity * (duration * 1.5f);
                JPH::RRayCast ray{ Misc::Convert::toJolt<JPH::RVec3>(flying.previous), Misc::Convert::toJolt<JPH::Vec3>(segment) };
                JPH::RayCastResult result;
                if (segment.length2() > 1e-6f && system.GetNarrowPhaseQuery().CastRay(ray, result, {}, layers, bodies))
                {
                    JPH::BodyLockRead lock(system.GetBodyLockInterface(), result.mBodyID);
                    if (lock.Succeeded())
                    {
                        const JPH::RVec3 point = ray.GetPointOnRay(result.mFraction);
                        hit.mHit = true;
                        hit.mHitPos = Misc::Convert::toOsg(point);
                        hit.mHitNormal
                            = Misc::Convert::toOsg(lock.GetBody().GetWorldSpaceSurfaceNormal(result.mSubShapeID2, point));
                        if (const auto user = lock.GetBody().GetUserData())
                            if (auto* holder = Misc::Convert::toPointerFromUserData<PtrHolder>(user))
                                hit.mHitObject = holder->getPtr();
                    }
                }
            }
            if (hit.mHit && !hit.mHitObject.isEmpty() && hit.mHitObject.getClass().isActor()
                && std::find(flying.struck.begin(), flying.struck.end(), hit.mHitObject.mRef) == flying.struck.end())
            {
                ThrownObjectHit report;
                report.item = flying.item;
                report.victim = hit.mHitObject;
                report.attacker = flying.owner;
                report.hitPos = hit.mHitPos;
                report.velocity = speed > 1.f ? velocity : (position - flying.previous) / duration;
                report.hitNormal = hit.mHitNormal;
                report.mass = flying.mass;
                report.adrenaline = flying.adrenaline;
                if (const auto rag = mBrutalRagdolls.find(hit.mHitObject.mRef); rag != mBrutalRagdolls.end() && rag->second)
                {
                    std::size_t part = 0;
                    osg::Vec3f point = hit.mHitPos;
                    osg::Vec3f dir = report.velocity;
                    if (dir.normalize() > 1e-3f
                        && rag->second->findKickPart(hit.mHitPos - dir * 20.f, dir, 40.f, -1.f, part, point) >= 0.f)
                        report.ragdollPart = static_cast<int>(part);
                }
                flying.struck.push_back(hit.mHitObject.mRef);
                mThrownObjectHits.push_back(report);
            }
            // A sharp loss of speed is an impact (sounds and decals for the world code)
            if (flying.lastSpeed - speed > 150.f && !flying.item.isEmpty())
                mDynamicImpacts.push_back({ flying.item, position, hit.mHit ? hit.mHitNormal : osg::Vec3f(0, 0, 1),
                    flying.lastSpeed });
            flying.lastSpeed = speed;
            flying.lastVelocity = velocity;
            flying.previous = position;
            if (speed < 60.f && flying.age > .5f)
            {
                it = mFlyingObjects.erase(it);
                continue;
            }
            ++it;
        }
    }

    std::string PhysicsSystem::chooseThrownReaction(const MWWorld::Ptr& ptr, const MWWorld::Ptr& attacker,
        const osg::Vec3f& hitPos, const osg::Vec3f& direction) const
    {
        osg::Vec3f fromDir(-direction.x(), -direction.y(), 0.f);
        if (fromDir.normalize() < 1e-4f && !attacker.isEmpty())
        {
            fromDir = attacker.getRefData().getPosition().asVec3() - ptr.getRefData().getPosition().asVec3();
            fromDir.z() = 0.f;
            if (fromDir.normalize() < 1e-4f)
                fromDir = osg::Vec3f(0, 1, 0);
        }
        else if (fromDir.length2() < 1e-4f)
            fromDir = osg::Vec3f(0, 1, 0);
        const float rotZ = ptr.getRefData().getPosition().rot[2];
        const osg::Vec3f npcForward(std::sin(rotZ), std::cos(rotZ), 0.f);
        const osg::Vec3f npcRight(std::cos(rotZ), -std::sin(rotZ), 0.f);
        const float frontDot = npcForward * fromDir;
        const float rightDot = npcRight * fromDir;
        const char* side = std::abs(frontDot) >= std::abs(rightDot) ? (frontDot >= 0.f ? "front" : "back")
                                                                    : (rightDot >= 0.f ? "right" : "left");
        bool head = false;
        MWBase::World* world = MWBase::Environment::get().getWorld();
        const auto* animation = world->getAnimation(ptr);
        if (animation)
            if (const auto headMat = animation->getBoneWorldMatrix("Bip01 Head"))
                head = hitPos.z() >= headMat->getTrans().z() - 6.f;
        if (!head && (!animation || !animation->getBoneWorldMatrix("Bip01 Head")))
        {
            const Actor* actor = getActor(ptr);
            const float height = actor ? 2.f * actor->getRenderingHalfExtents().z() : 128.f;
            head = hitPos.z() >= ptr.getRefData().getPosition().asVec3().z() + height * .72f;
        }
        return std::string("brutal_push_") + (head ? "head_" : "body_") + side;
    }

    ThrownObjectHitResult PhysicsSystem::applyNpcThrownHit(const ThrownObjectHit& hit)
    {
        ThrownObjectHitResult result;
        if (hit.victim.isEmpty() || !hit.victim.isInCell() || !hit.victim.getRefData().isEnabled()
            || !hit.victim.getClass().isActor() || hit.victim == hit.attacker)
            return result;
        auto& stats = hit.victim.getClass().getCreatureStats(hit.victim);
        if (!stats.mBrutalClinchOpponent.ptrOrEmpty().isEmpty())
            return result;

        if (const auto rag = mBrutalRagdolls.find(hit.victim.mRef); rag != mBrutalRagdolls.end() && rag->second)
        {
            osg::Vec3f dir = hit.velocity;
            const float speed = dir.normalize();
            if (speed < 1e-3f)
                dir = osg::Vec3f(0, 1, 0);
            std::size_t part = 0;
            if (hit.ragdollPart >= 0 && static_cast<std::size_t>(hit.ragdollPart) < rag->second->partCount())
                part = static_cast<std::size_t>(hit.ragdollPart);
            else
            {
                osg::Vec3f point = hit.hitPos;
                if (rag->second->findKickPart(hit.hitPos - dir * 20.f, dir, 70.f, -1.f, part, point) < 0.f)
                    part = 0;
            }
            if (stats.isDead())
            {
                osg::Vec3f horiz(dir.x(), dir.y(), 0.f);
                if (horiz.normalize() < 1e-3f)
                    horiz = osg::Vec3f(0.f, 1.f, 0.f);
                const float massScale = std::clamp(0.45f + std::sqrt(std::max(0.25f, hit.mass)) * 0.22f, 0.55f, 1.45f);
                const float adrScale = hit.adrenaline ? 1.35f : 1.f;
                const float localSpeed = std::clamp(speed * 0.34f * massScale * adrScale, 90.f, 400.f);
                const float carrySpeed = std::clamp(speed * 0.14f * massScale * adrScale, 35.f, 200.f);
                const osg::Vec3f localDeltaV
                    = horiz * localSpeed + osg::Vec3f(0.f, 0.f, std::clamp(localSpeed * 0.22f, 16.f, 75.f));
                const osg::Vec3f carryDeltaV
                    = horiz * carrySpeed + osg::Vec3f(0.f, 0.f, std::clamp(carrySpeed * 0.24f, 12.f, 45.f));
                result.applied = rag->second->applyCorpseImpulse(part, hit.hitPos, localDeltaV, carryDeltaV, false);
                result.headHit = rag->second->isDetachedHeadPart(part);
                return result;
            }
            rag->second->applyKick(part, hit.velocity * std::clamp(hit.mass * .12f, .2f, .5f), hit.hitPos);
            if (hit.attacker == MWMechanics::getPlayer())
                MWBase::Environment::get().getWindowManager()->setEnemy(hit.victim);
            result.applied = true;
            result.knockedDown = true;
            return result;
        }
        if (stats.isDead())
            return result;

        osg::Vec3f horiz(hit.velocity.x(), hit.velocity.y(), 0.f);
        if (horiz.normalize() < 1e-3f && !hit.attacker.isEmpty())
        {
            horiz = hit.victim.getRefData().getPosition().asVec3() - hit.attacker.getRefData().getPosition().asVec3();
            horiz.z() = 0.f;
            if (horiz.normalize() < 1e-3f)
                horiz = osg::Vec3f(0, 1, 0);
        }
        else if (horiz.length2() < 1e-3f)
            horiz = osg::Vec3f(0, 1, 0);

        const float speed = hit.velocity.length();
        const float kinetic = hit.mass * (speed / 900.f);
        const ESM::RefId objId = hit.item.isEmpty() ? ESM::RefId() : hit.item.getCellRef().getRefId();
        result.reaction = chooseThrownReaction(hit.victim, hit.attacker, hit.hitPos, horiz);
        result.headHit = result.reaction.find("head_") != std::string::npos;
        // An ordinary throw hurts in proportion to the object's momentum; the head takes more. A bottle costs
        // about a tenth of a townsperson's health, a warhammer a third.
        const float damage = hit.adrenaline ? std::clamp(14.f + kinetic * 9.f, 14.f, 45.f)
                                            : std::clamp(6.f + kinetic * 6.f, 6.f, 30.f) * (result.headHit ? 1.75f : 1.f);
        const float fatigueDamage = hit.adrenaline ? 40.f : (result.headHit ? 35.f : 22.f);
        result.damage = damage;
        result.applied = true;
        // A head hit usually fells the victim: from 60% for light objects to 90% for heavy ones
        const bool headKnockdown = !hit.adrenaline && result.headHit
            && Misc::Rng::rollProbability(MWBase::Environment::get().getWorld()->getPrng())
                < std::clamp(.6f + hit.mass * .1f, .6f, .9f);
        const auto damageVictim = [&] {
            hit.victim.getClass().onHit(hit.victim, { { "health", damage }, { "fatigue", fatigueDamage } }, objId,
                hit.attacker, true, MWMechanics::DamageSourceType::Ranged);
        };
        if (hit.adrenaline)
        {
            const float pushSpeed = std::clamp(440.f + std::min(hit.mass, 16.f) * 3.5f, 440.f, 496.f);
            const osg::Vec3f push = horiz * pushSpeed + osg::Vec3f(0, 0, pushSpeed * .24f);
            result.knockedDown = applyNpcKickImpl(hit.victim, push, hit.attacker, false, true, false);
            const bool previousPowered = std::exchange(stats.mBrutalKillFromPowered, true);
            damageVictim();
            stats.mBrutalKillFromPowered = previousPowered;
        }
        else if (headKnockdown
            && (result.knockedDown = applyNpcKickImpl(hit.victim,
                    horiz * std::clamp(300.f + hit.mass * 10.f, 300.f, 440.f) + osg::Vec3f(0, 0, 70.f), hit.attacker,
                    false, true, false)))
            damageVictim();
        else
        {
            damageVictim();
            if (!stats.isDead())
            {
                const float pushSpeed = std::clamp(220.f + hit.mass * 12.f, 240.f, 440.f);
                const osg::Vec3f push = horiz * pushSpeed + osg::Vec3f(0, 0, pushSpeed * .35f);
                result.knockedDown = applyNpcKickImpl(hit.victim, push, hit.attacker, false, false, false, true);
            }
        }
        if (hit.attacker == MWMechanics::getPlayer())
            MWBase::Environment::get().getWindowManager()->setEnemy(hit.victim);
        return result;
    }

    // ---- detached fragments ------------------------------------------------------------------------------

    std::pair<MWWorld::Ptr, unsigned> PhysicsSystem::findDetachedGrabFragment(
        const MWWorld::Ptr& player, const osg::Vec3f& from, const osg::Vec3f& to) const
    {
        if (!Settings::game().mBrutalObjectGrab || !player.isInCell() || mBrutalRagdolls.empty())
            return {};
        auto& system = const_cast<PhysicsTaskScheduler&>(*mTaskScheduler).getPhysicsSystem();
        const Actor* actor = getActor(player);
        IgnoreBodiesFilter bodies;
        if (actor && !actor->getPhysicsBody().IsInvalid())
            bodies.mIgnored.push_back(actor->getPhysicsBody());
        class GrabLayers final : public JPH::ObjectLayerFilter
        {
        public:
            bool ShouldCollide(JPH::ObjectLayer layer) const override
            {
                return (layer & (Layers::WORLD | Layers::DOOR | Layers::HEIGHTMAP | Layers::DYNAMIC_WORLD | Layers::ACTOR)) != 0;
            }
        } layers;
        struct Hit
        {
            JPH::BodyID body;
            float fraction = 2.f;
        };
        const auto cast = [&](const osg::Vec3f& end) {
            JPH::RRayCast ray{ Misc::Convert::toJolt<JPH::RVec3>(from), Misc::Convert::toJolt<JPH::Vec3>(end - from) };
            JPH::RayCastResult result;
            Hit hit;
            if (system.GetNarrowPhaseQuery().CastRay(ray, result, {}, layers, bodies))
                hit = { result.mBodyID, result.mFraction };
            return hit;
        };
        const auto fragmentAt = [&](const Hit& hit) -> std::pair<MWWorld::Ptr, unsigned> {
            if (hit.body.IsInvalid())
                return {};
            for (const auto& [ref, ragdoll] : mBrutalRagdolls)
                if (ragdoll)
                    if (const unsigned fragment = ragdoll->detachedFragment(hit.body))
                    {
                        if (!ragdoll->canGrabDetachedFragment(fragment))
                            return {};
                        const auto ptr = ragdoll->getPtr();
                        if (ptr.isInCell() && ptr.getRefData().isEnabled()
                            && ptr.getCell()->getCell()->getWorldSpace() == player.getCell()->getCell()->getWorldSpace())
                            return { ptr, fragment };
                    }
            return {};
        };
        const Hit central = cast(to);
        if (auto found = fragmentAt(central); found.second)
            return found;
        // A small crosshair tolerance covers the edges of irregular skin and a fragment still rolling
        osg::Vec3f forward = to - from;
        const float reach = forward.normalize();
        if (reach < 1.f)
            return {};
        osg::Vec3f right = forward ^ osg::Vec3f(0, 0, 1);
        if (right.normalize() < .001f)
            right.set(1, 0, 0);
        const osg::Vec3f up = right ^ forward;
        std::pair<MWWorld::Ptr, unsigned> best;
        float fraction = std::min(1.f, central.fraction + .045f);
        for (const auto& lateral : { right, -right, up, -up })
        {
            osg::Vec3f direction = forward + lateral * .036f;
            direction.normalize();
            const Hit hit = cast(from + direction * reach);
            if (hit.fraction < fraction)
                if (auto found = fragmentAt(hit); found.second)
                {
                    best = std::move(found);
                    fraction = hit.fraction;
                }
        }
        return best;
    }

    float PhysicsSystem::getMinDetachedFragmentDistance(const MWWorld::Ptr& ptr, const osg::Vec3f& from) const
    {
        const auto found = mBrutalRagdolls.find(ptr.mRef);
        if (found == mBrutalRagdolls.end() || !found->second)
            return std::numeric_limits<float>::infinity();
        return found->second->minDetachedFragmentDistance(from);
    }

    MWWorld::DetachedFragmentValues PhysicsSystem::getDetachedFragmentDistances(
        const MWWorld::Ptr& ptr, const osg::Vec3f& from) const
    {
        const auto found = mBrutalRagdolls.find(ptr.mRef);
        if (found == mBrutalRagdolls.end() || !found->second)
            return {};
        return found->second->detachedFragmentDistances(from);
    }

    // ---- ragdoll hits ------------------------------------------------------------------------------------

    bool PhysicsSystem::applyNpcRagdollKick(const MWWorld::Ptr& ptr, const osg::Vec3f& velocity, const osg::Vec3f& point)
    {
        const auto found = mBrutalRagdolls.find(ptr.mRef);
        if (found == mBrutalRagdolls.end() || !found->second)
            return false;
        osg::Vec3f direction = velocity;
        if (direction.normalize() < 1e-3f)
            return false;
        std::size_t part = 0;
        osg::Vec3f contact = point;
        if (found->second->findKickPart(point - direction * 20.f, direction, 100.f, -1.f, part, contact) < 0.f)
            part = 0;
        return found->second->applyKick(part, velocity, point);
    }

    bool PhysicsSystem::applyNpcMeleeLedgePush(
        const MWWorld::Ptr& ptr, const osg::Vec3f& velocity, const MWWorld::Ptr& attacker)
    {
        // A knockdown push into ragdoll (the caller has already checked for the ledge)
        return applyNpcKickImpl(ptr, velocity, attacker, false, true, false);
    }

    bool PhysicsSystem::isNpcGroundedRagdoll(const MWWorld::Ptr& ptr) const
    {
        const auto found = mPushRagdolls.find(ptr.mRef);
        return found != mPushRagdolls.end() && found->second.supported;
    }

    bool PhysicsSystem::applyNpcRagdollGroundFinisherImpulse(
        const MWWorld::Ptr& ptr, const osg::Vec3f& point, float strength, bool pullOut)
    {
        if (!Settings::game().mBrutalRagdoll || ptr.isEmpty() || !point.valid())
            return false;
        const auto found = mBrutalRagdolls.find(ptr.mRef);
        return found != mBrutalRagdolls.end() && found->second
            && found->second->applyGroundFinisherImpulse(point, strength, pullOut);
    }

    bool PhysicsSystem::applyProjectileRagdollHit(const MWWorld::Ptr& target, const osg::Vec3f& hitPosition,
        const osg::Vec3f& velocity, const MWWorld::Ptr& projectile)
    {
        if (!Settings::game().mBrutalRagdoll || target.isEmpty() || !hitPosition.valid() || !velocity.valid())
            return false;
        const auto rag = mBrutalRagdolls.find(target.mRef);
        if (rag == mBrutalRagdolls.end() || !rag->second || mPushRagdolls.contains(target.mRef))
            return false;
        const auto& stats = target.getClass().getCreatureStats(target);
        if (!stats.isDead() || stats.mBrutalGroundFinisherVictim)
            return false;
        osg::Vec3f dir = velocity;
        const float speed = dir.normalize();
        if (speed < 1.f)
            return false;
        const unsigned heldMask = (target == mHeldObject && mHeldFragment != 0) ? heldFragmentMask(mHeldFragment) : 0u;
        float weight = 0.2f;
        if (!projectile.isEmpty())
            weight = std::clamp(projectile.getClass().getWeight(projectile), 0.1f, 5.f);
        const float massScale = std::clamp(0.85f + std::sqrt(weight) * 0.25f, 0.90f, 1.35f);
        const float speedScale = std::clamp(speed / 2400.f, 0.35f, 1.40f);
        const float localSpeed = std::clamp(85.f * massScale * speedScale, 35.f, 135.f);
        const float carrySpeed = std::clamp(18.f * massScale * speedScale, 8.f, 32.f);
        osg::Vec3f pushDir = dir;
        if (pushDir.z() < -0.5f)
        {
            pushDir.z() *= 0.35f;
            if (pushDir.normalize() < 1e-3f)
                pushDir = dir;
        }
        const osg::Vec3f localDeltaV = pushDir * localSpeed + osg::Vec3f(0.f, 0.f, 14.f);
        const osg::Vec3f carryDeltaV = pushDir * carrySpeed + osg::Vec3f(0.f, 0.f, 6.f);
        return rag->second->applyCorpseImpulseAtPoint(hitPosition, localDeltaV, carryDeltaV, true, heldMask);
    }

    bool PhysicsSystem::applyMeleeRagdollHit(const MWWorld::Ptr& attacker, const MWWorld::Ptr& weapon, int attackType,
        float attackStrength, bool charged, bool weak, bool slashRight, const osg::Vec3f& origin,
        const osg::Vec3f& forward, float reach)
    {
        if (!Settings::game().mBrutalRagdoll || mBrutalRagdolls.empty() || attacker.isEmpty() || !attacker.isInCell()
            || !origin.valid() || !forward.valid() || reach <= 1.f)
            return false;
        osg::Vec3f dir = forward;
        if (dir.normalize() < 1e-3f)
            return false;
        osg::Vec3f right = dir ^ osg::Vec3f(0.f, 0.f, 1.f);
        if (right.normalize() < 1e-3f)
        {
            const float yaw = attacker.getRefData().getPosition().rot[2];
            right.set(std::cos(yaw), -std::sin(yaw), 0.f);
        }
        const osg::Vec3f up = right ^ dir;

        // A compact attack-shaped ray fan: looking down and swinging at a lying corpse connects, swinging in the
        // air above one does not
        std::vector<osg::Vec3f> rays{ dir };
        const auto fan = [&](const osg::Vec3f& axis, std::initializer_list<float> angles) {
            for (const float angle : angles)
            {
                osg::Vec3f r = dir + axis * angle;
                r.normalize();
                rays.push_back(r);
            }
        };
        if (attackType == ESM::Weapon::AT_Slash)
        {
            fan(right, { -0.22f, -0.11f, 0.11f, 0.22f });
            fan(up, { -0.10f, 0.10f });
        }
        else if (attackType == ESM::Weapon::AT_Chop)
        {
            fan(up, { -0.22f, -0.11f, 0.11f, 0.22f });
            fan(right, { -0.09f, 0.09f });
        }
        else
        {
            fan(right, { -0.09f, 0.09f });
            fan(up, { -0.09f, 0.09f });
        }

        auto& system = mTaskScheduler->getPhysicsSystem();
        const Actor* attackerActor = getActor(attacker);
        IgnoreBodiesFilter bodies;
        if (attackerActor && !attackerActor->getPhysicsBody().IsInvalid())
            bodies.mIgnored.push_back(attackerActor->getPhysicsBody());
        class CorpseLayers final : public JPH::ObjectLayerFilter
        {
        public:
            bool ShouldCollide(JPH::ObjectLayer layer) const override
            {
                return (layer & (Layers::WORLD | Layers::DOOR | Layers::HEIGHTMAP | Layers::DYNAMIC_WORLD)) != 0;
            }
        } layers;

        const ESM::RefId attackerSpace = attacker.getCell()->getCell()->getWorldSpace();
        Ragdoll* bestRagdoll = nullptr;
        MWWorld::Ptr bestPtr;
        std::size_t bestPart = 0;
        osg::Vec3f bestPoint, bestNormal(0.f, 0.f, 1.f);
        float bestFraction = 2.f;
        for (const osg::Vec3f& rayDir : rays)
        {
            JPH::RRayCast ray{ Misc::Convert::toJolt<JPH::RVec3>(origin), Misc::Convert::toJolt<JPH::Vec3>(rayDir * reach) };
            JPH::RayCastResult result;
            if (!system.GetNarrowPhaseQuery().CastRay(ray, result, {}, layers, bodies) || result.mFraction >= bestFraction)
                continue;
            for (const auto& [ref, ragdoll] : mBrutalRagdolls)
            {
                if (!ragdoll || mPushRagdolls.contains(ref))
                    continue;
                const auto& parts = ragdoll->getCollisionBodies();
                const auto foundBody = std::find(parts.begin(), parts.end(), result.mBodyID);
                if (foundBody == parts.end())
                    continue;
                const auto ragPtr = ragdoll->getPtr();
                if (!ragPtr.isInCell() || !ragPtr.getRefData().isEnabled()
                    || ragPtr.getCell()->getCell()->getWorldSpace() != attackerSpace)
                    continue;
                const auto& stats = ragPtr.getClass().getCreatureStats(ragPtr);
                if (!stats.isDead() || stats.mBrutalGroundFinisherVictim)
                    continue;
                if (ragPtr == mHeldObject && mHeldFragment != 0 && ragdoll->detachedFragment(result.mBodyID) == mHeldFragment)
                    continue;
                bestRagdoll = ragdoll.get();
                bestPtr = ragPtr;
                bestPart = static_cast<std::size_t>(std::distance(parts.begin(), foundBody));
                const JPH::RVec3 point = ray.GetPointOnRay(result.mFraction);
                bestPoint = Misc::Convert::toOsg(point);
                JPH::BodyLockRead lock(system.GetBodyLockInterface(), result.mBodyID);
                if (lock.Succeeded())
                    bestNormal = Misc::Convert::toOsg(lock.GetBody().GetWorldSpaceSurfaceNormal(result.mSubShapeID2, point));
                bestFraction = result.mFraction;
                break;
            }
        }
        if (!bestRagdoll)
            return false;

        osg::Vec3f horizForward(dir.x(), dir.y(), 0.f);
        if (horizForward.normalize() < 1e-3f)
        {
            const float yaw = attacker.getRefData().getPosition().rot[2];
            horizForward.set(std::sin(yaw), std::cos(yaw), 0.f);
        }
        osg::Vec3f pushDir;
        if (attackType == ESM::Weapon::AT_Slash)
            pushDir = right * ((slashRight ? -1.f : 1.f) * 0.80f) + horizForward * 0.45f;
        else if (attackType == ESM::Weapon::AT_Chop)
            pushDir = horizForward * 0.85f;
        else
            pushDir = horizForward;
        if (pushDir.normalize() < 1e-3f)
            pushDir = horizForward;
        float weight = 2.f;
        if (!weapon.isEmpty() && weapon.getType() == ESM::REC_WEAP)
            weight = std::clamp(weapon.get<ESM::Weapon>()->mBase->mData.mWeight, 1.f, 45.f);
        const float weightScale = std::clamp(0.75f + std::sqrt(weight) * 0.14f, 0.85f, 1.65f);
        const float chargeScale
            = weak ? 0.50f : (charged ? 1.35f : (0.70f + 0.40f * std::clamp(attackStrength, 0.f, 1.f)));
        const float localSpeed = std::clamp(190.f * weightScale * chargeScale, 100.f, 420.f);
        const float carrySpeed = std::clamp(65.f * weightScale * chargeScale, 30.f, 190.f);
        const osg::Vec3f localDeltaV = pushDir * localSpeed + osg::Vec3f(0.f, 0.f, std::clamp(localSpeed * 0.22f, 18.f, 80.f));
        const osg::Vec3f carryDeltaV = pushDir * carrySpeed + osg::Vec3f(0.f, 0.f, std::clamp(carrySpeed * 0.24f, 12.f, 45.f));
        if (!bestRagdoll->applyCorpseImpulse(bestPart, bestPoint, localDeltaV, carryDeltaV, true))
            return false;

        const std::string_view kind
            = attackType == ESM::Weapon::AT_Slash ? "slash" : attackType == ESM::Weapon::AT_Chop ? "chop" : "thrust";
        const bool werewolfAttacker
            = attacker.getClass().isNpc() && attacker.getClass().getNpcStats(attacker).isWerewolf();
        const bool meleeWeaponCut = !weapon.isEmpty() && weapon.getType() == ESM::REC_WEAP
            && (attackType == ESM::Weapon::AT_Slash || attackType == ESM::Weapon::AT_Chop);
        MWBase::World* world = MWBase::Environment::get().getWorld();
        if (Settings::game().mBrutalEnabled && Settings::game().mBrutalDismemberment && (meleeWeaponCut || werewolfAttacker))
        {
            const std::string_view zone = bestRagdoll->classifyCorpseHitZone(bestPart, bestPoint);
            const auto* animation = world->getAnimation(bestPtr);
            if (!zone.empty() && animation)
            {
                const auto caps = classifyHumanoidDismemberment(bestPtr, animation);
                if (caps.allowed)
                    MWBase::Environment::get().getLuaManager()->corpseMeleeHit(
                        attacker, bestPtr, weapon, kind, charged, weak, zone, caps.canSeverLegs, bestPoint, pushDir);
            }
        }
        // Sound at the actual hit point: detached heads and limbs can lie far from the corpse reference
        MWBase::SoundManager* sndMgr = MWBase::Environment::get().getSoundManager();
        const float hitPitch = charged ? 0.92f : 1.02f;
        const bool redBlood = (bestPtr.getType() == ESM::NPC::sRecordId && bestPtr.get<ESM::NPC>()->mBase->mBloodType == 0)
            || (bestPtr.getType() == ESM::Creature::sRecordId && bestPtr.get<ESM::Creature>()->mBase->mBloodType == 0);
        const bool metallicCorpse
            = bestPtr.getType() == ESM::Creature::sRecordId && bestPtr.get<ESM::Creature>()->mBase->mBloodType == 2;
        if (metallicCorpse)
        {
            if (!sndMgr->playSound3D(bestPoint, ESM::RefId::stringRefId("Brutal Sword Stone"), 0.75f, hitPitch))
                sndMgr->playSound3D(bestPoint, ESM::RefId::stringRefId("Heavy Armor Hit"), 0.85f, hitPitch);
        }
        else if (!redBlood || !sndMgr->playSound3D(bestPoint, ESM::RefId::stringRefId("Brutal Flesh Hit"), 0.85f, hitPitch))
            sndMgr->playSound3D(bestPoint, ESM::RefId::stringRefId("Health Damage"), 0.85f, hitPitch);
        if (Settings::game().mBrutalEnabled && redBlood)
        {
            if (Settings::game().mNpcBloodDecals)
                if (auto* anim = dynamic_cast<MWRender::ActorAnimation*>(world->getAnimation(bestPtr)))
                    if (anim->addBloodDecal(bestPoint, bestNormal, kind, charged, -1))
                        MWBase::Environment::get().getLuaManager()->storeNpcBloodDecals(bestPtr, anim->getBloodDecalData());
            if (Settings::game().mBrutalWeaponBlood && !weapon.isEmpty() && attacker.getClass().isNpc())
                if (auto* attackerNpc = dynamic_cast<MWRender::NpcAnimation*>(world->getAnimation(attacker)))
                {
                    bool left = false;
                    if (attacker.getClass().hasInventoryStore(attacker))
                    {
                        auto& inv = attacker.getClass().getInventoryStore(attacker);
                        const auto it = inv.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
                        left = it != inv.end() && *it == weapon;
                    }
                    attackerNpc->addWeaponBlood(bestPoint, kind, charged, left);
                }
        }
        return true;
    }

    // ---- raised shields --------------------------------------------------------------------------------

    void PhysicsSystem::updateProjectileShields(float duration)
    {
        // Flying projectiles meet a raised shield before the body behind it (the shield is not a physics body)
        if (!mProjectileShields || mProjectileShields->empty() || duration <= 0.f)
            return;
        auto& bi = mTaskScheduler->getBodyInterface();
        for (const auto& [id, projectile] : mProjectiles)
        {
            if (!projectile || !projectile->isActive() || projectile->getPhysicsBody().IsInvalid())
                continue;
            const osg::Vec3f from = Misc::Convert::toOsg(bi.GetCenterOfMassPosition(projectile->getPhysicsBody()));
            const osg::Vec3f velocity = Misc::Convert::toOsg(bi.GetLinearVelocity(projectile->getPhysicsBody()));
            const osg::Vec3f to = from + velocity * duration;
            const MWWorld::Ptr caster = projectile->getCaster();
            std::optional<ProjectileShield::Contact> best;
            const ProjectileShield* bestShield = nullptr;
            float limit = 1.f;
            for (const auto& shield : *mProjectileShields)
            {
                if (!caster.isEmpty() && shield.mActor == caster.getCellRef().getRefNum())
                    continue;
                if (const auto contact = shield.intersect(from, to, limit))
                {
                    best = contact;
                    bestShield = &shield;
                    limit = contact->mFraction;
                }
            }
            if (best && bestShield)
            {
                projectile->setHitType(ProjectileHitType::Shield);
                projectile->hit(bestShield->mCollider, best->mPoint, best->mNormal);
            }
        }
    }
}
