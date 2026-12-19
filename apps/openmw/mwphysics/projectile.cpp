#include <algorithm>
#include <cmath>
#include <memory>

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>

#include <components/misc/convert.hpp>
#include <components/physicshelpers/collisionobject.hpp>

#include "actor.hpp"
#include "joltlayers.hpp"
#include "mtphysics.hpp"
#include "object.hpp"
#include "../mwrender/npcguardik.hpp"
#include "collisiontype.hpp"
#include "projectile.hpp"

namespace MWPhysics
{
    ProjectileHitType getProjectileHitType(int collisionGroup)
    {
        if (collisionGroup == CollisionType_Water)
            return ProjectileHitType::Water;
        if (collisionGroup == CollisionType_HeightMap)
            return ProjectileHitType::Terrain;
        if (collisionGroup == CollisionType_Projectile)
            return ProjectileHitType::Projectile;
        return ProjectileHitType::World;
    }

    ProjectileWaterProfile getProjectileWaterProfile(bool thrown)
    {
        if (thrown)
            return { 0.60f, 0.0081f, 0.60f, 320.f };
        return { 0.60f, 0.0060f, 0.25f, 320.f };
    }

    UnderwaterAim predictUnderwaterAim(float distance, float launchSpeed, float airGravity, bool thrown)
    {
        const auto profile = getProjectileWaterProfile(thrown);
        if (launchSpeed <= profile.mDropSpeed || distance <= 0.f)
            return {};
        // Invert the same straight-line quadratic drag integral as the
        // simulation. Stop prediction when the missile becomes a loose prop.
        const float k = profile.mQuadraticDrag;
        const float kd = std::min(k * distance, std::log(launchSpeed / profile.mDropSpeed));
        const float kv = k * launchSpeed;
        // First-order gravity deflection, including drag on vertical speed.
        const float drop = airGravity * profile.mGravityScale * (std::expm1(2 * kd) - 2 * kd) / (4 * kv * kv);
        return { std::expm1(kd) / kv, drop };
    }

    ProjectileMediumStep stepProjectileInMedium(const osg::Vec3f& position, const osg::Vec3f& velocity,
        float duration, float airGravity, std::optional<float> waterHeight, bool thrown)
    {
        const ProjectileWaterProfile profile = getProjectileWaterProfile(thrown);
        if (duration <= 0.f)
        {
            const bool inWater = waterHeight && position.z() < *waterHeight;
            return { velocity, velocity, inWater, inWater,
                inWater && velocity.length2() <= profile.mDropSpeed * profile.mDropSpeed };
        }

        struct SegmentResult
        {
            osg::Vec3f mEndPos;
            osg::Vec3f mEndVel;
        };

        const auto integrateSegment = [&](const osg::Vec3f& pos, const osg::Vec3f& vel, float dt,
                                          bool inWater) -> SegmentResult {
            if (dt <= 0.f)
                return { pos, vel };
            if (!inWater)
            {
                const osg::Vec3f endVel = vel - osg::Vec3f(0.f, 0.f, airGravity * dt);
                return { pos + endVel * dt, endVel };
            }
            const float speed = vel.length();
            const float u = profile.mQuadraticDrag * speed * dt;
            const float endScale = 1.f / (1.f + u);
            const float avgScale = u > 1e-4f ? std::log1p(u) / u : (1.f - 0.5f * u + (u * u) / 3.f);
            const float waterGravity = airGravity * profile.mGravityScale;
            const osg::Vec3f endVel = vel * endScale - osg::Vec3f(0.f, 0.f, waterGravity * dt);
            const osg::Vec3f avgVel = vel * avgScale - osg::Vec3f(0.f, 0.f, 0.5f * waterGravity * dt);
            return { pos + avgVel * dt, endVel };
        };

        if (!waterHeight)
        {
            const SegmentResult air = integrateSegment(position, velocity, duration, false);
            return { air.mEndVel, air.mEndVel, false, false, false };
        }

        const float wh = *waterHeight;
        const bool startInWater = position.z() < wh;
        const SegmentResult probe = integrateSegment(position, velocity, duration, startInWater);
        const bool endInWater = probe.mEndPos.z() < wh;

        SegmentResult finalResult = probe;
        bool touchedWater = startInWater || endInWater;
        if (startInWater != endInWater)
        {
            const float dz = probe.mEndPos.z() - position.z();
            const float fraction = std::abs(dz) > 1e-6f ? std::clamp((wh - position.z()) / dz, 0.f, 1.f) : 0.f;
            const float dt1 = duration * fraction;
            const float dt2 = duration - dt1;
            const SegmentResult mid = integrateSegment(position, velocity, dt1, startInWater);
            finalResult = integrateSegment(mid.mEndPos, mid.mEndVel, dt2, !startInWater);
            touchedWater = true;
        }

        const osg::Vec3f sweepVel = (finalResult.mEndPos - position) / duration;
        const bool finalInWater = finalResult.mEndPos.z() < wh;
        const bool shouldDrop
            = finalInWater && finalResult.mEndVel.length2() <= profile.mDropSpeed * profile.mDropSpeed;
        return { finalResult.mEndVel, sweepVel, finalInWater, touchedWater, shouldDrop };
    }

    float projectileKineticEnergyScale(float currentSpeed, float airLaunchSpeed, bool touchedWater)
    {
        if (!touchedWater || airLaunchSpeed <= 1e-3f)
            return 1.f;
        const float ratio = std::max(0.f, currentSpeed) / airLaunchSpeed;
        return std::clamp(ratio * ratio, 0.f, 1.f);
    }

    std::optional<osg::Vec3f> intersectWaterSurface(const osg::Vec3f& from, const osg::Vec3f& to, float waterHeight)
    {
        const float d0 = from.z() - waterHeight;
        const float d1 = to.z() - waterHeight;
        if ((d0 >= 0.f && d1 >= 0.f) || (d0 < 0.f && d1 < 0.f))
            return std::nullopt;
        const float dz = to.z() - from.z();
        if (std::abs(dz) <= 1e-6f)
            return std::nullopt;
        const float t = std::clamp((waterHeight - from.z()) / dz, 0.f, 1.f);
        osg::Vec3f point = from + (to - from) * t;
        point.z() = waterHeight;
        return point;
    }

    std::optional<ProjectileShield::Contact> ProjectileShield::intersect(
        const osg::Vec3f& from, const osg::Vec3f& to, float limit) const
    {
        const osg::Vec3f travel = to - from;
        const float horizontalLength = std::hypot(travel.x(), travel.y());
        constexpr float minimumFrontalDot = 0.34202014f; // cos(70 degrees)
        if (horizontalLength < 1e-3f || -(travel * mForward) < minimumFrontalDot * horizontalLength)
            return {};

        // Reject rays outside the world-space bounds before testing the shield triangles.
        float start = 0.f;
        float end = limit;
        for (unsigned axis = 0; axis < 3; ++axis)
        {
            if (std::abs(travel[axis]) < 1e-6f)
            {
                if (from[axis] < mBounds._min[axis] || from[axis] > mBounds._max[axis])
                    return {};
                continue;
            }
            const float t0 = (mBounds._min[axis] - from[axis]) / travel[axis];
            const float t1 = (mBounds._max[axis] - from[axis]) / travel[axis];
            const auto [near, far] = std::minmax(t0, t1);
            start = std::max(start, near);
            end = std::min(end, far);
            if (start > end)
                return {};
        }

        std::optional<Contact> closest;
        for (const auto& triangle : mTriangles)
        {
            const auto fraction = MWRender::NpcGuardIk::segmentTriangleHit(from, to, triangle);
            if (!fraction || *fraction > limit)
                continue;
            osg::Vec3f normal = (triangle[1] - triangle[0]) ^ (triangle[2] - triangle[0]);
            normal.normalize();
            if (normal * travel > 0.f)
                normal = -normal;
            closest = Contact{ *fraction, from + travel * *fraction, normal };
            limit = *fraction;
        }
        return closest;
    }

    Projectile::Projectile(const MWWorld::Ptr& caster, const osg::Vec3f& position, float radius,
        PhysicsTaskScheduler* scheduler, PhysicsSystem* physicssystem)
        : PtrHolder(MWWorld::Ptr(), position)
        , mHitWater(false)
        , mActive(true)
        , mHitPosition(0.f, 0.f, 0.f)
        , mHitNormal(0.f, 0.f, 1.f)
        , mPhysics(physicssystem)
        , mTaskScheduler(scheduler)
    {
        mPosition = position;
        mPreviousPosition = position;
        setCaster(caster);

        JPH::BodyCreationSettings bodyCreationSettings
            = PhysicsSystemHelpers::makePhysicsBodySettings(new JPH::SphereShape(radius), mPosition,
                osg::Quat(1.0f, 0.0f, 0.0f, 0.0f), Layers::PROJECTILE, JPH::EMotionType::Dynamic);

        bodyCreationSettings.mMotionQuality
            = JPH::EMotionQuality::LinearCast; // Important for accurate collision detection at speed/small radius
        bodyCreationSettings.mMassPropertiesOverride.mMass = 10000.0f; // Very high mass so it cant be moved
        bodyCreationSettings.mOverrideMassProperties = JPH::EOverrideMassProperties::MassAndInertiaProvided;
        bodyCreationSettings.mGravityFactor = 0.0f; // Gravity managed manually
        bodyCreationSettings.mLinearDamping = 0.0f;
        bodyCreationSettings.mFriction = 0.0f;
        bodyCreationSettings.mRestitution = 0.0f;
        bodyCreationSettings.mMaxLinearVelocity = 10000.0f;

        mPhysicsBody = mTaskScheduler->createPhysicsBody(bodyCreationSettings);
        if (mPhysicsBody != nullptr)
        {
            mPhysicsBody->SetUserData(reinterpret_cast<uintptr_t>(this));
            mTaskScheduler->addCollisionObject(mPhysicsBody);
        }
    }

    Projectile::~Projectile()
    {
        if (!mActive)
            mPhysics->reportCollision(mHitPosition, mHitNormal);

        if (mPhysicsBody != nullptr)
        {
            // Clear UserData before destroying to prevent dangling pointer access
            mPhysicsBody->SetUserData(0);
            mTaskScheduler->removeCollisionObject(mPhysicsBody);
            mTaskScheduler->destroyCollisionObject(mPhysicsBody);
        }
    }

    osg::Vec3f Projectile::getSimulationPosition() const
    {
        // OPTIMIZATION: dont do each call to here, but each update frame?
        // right now its ok because this method is called only once per projectile update
        JPH::BodyLockRead lock(mTaskScheduler->getBodyLockInterface(), getPhysicsBody());
        if (lock.Succeeded())
        {
            const JPH::Body& body = lock.GetBody();
            auto targetTransform = body.GetCenterOfMassTransform();
            return Misc::Convert::toOsg(targetTransform.GetTranslation());
        }

        return osg::Vec3f(0.0f, 0.0f, 0.0f);
    }

    bool Projectile::onContactValidate(const JPH::Body& withBody)
    {
        // if inactive while still in simulation, skip all collisions
        if (!isActive())
            return false;

        // don't hit the caster
        if (withBody.GetID() == mCasterColObj)
            return false;

        // Check if projectile or actor and if we should skip collision with them
        // typically useful for NPCs whos projectiles cannot collide with someone they arent targetting
        switch (withBody.GetObjectLayer())
        {
            case Layers::PROJECTILE:
            {
                // Check UserData is non-zero before converting (it's set to 0 when object is being destroyed)
                uintptr_t userData = withBody.GetUserData();
                if (userData != 0)
                {
                    Projectile* projectileHolder = Misc::Convert::toPointerFromUserData<Projectile>(userData);
                    if (projectileHolder)
                    {
                        if (!projectileHolder->isActive())
                            return false;
                        if (!isValidTarget(projectileHolder->getCasterCollisionObject()))
                            return false;
                    }
                }
                break;
            }
            case Layers::ACTOR:
            {
                if (!isValidTarget(withBody.GetID()))
                    return false;
                break;
            }
        }

        // Allow the collisions and gather contacts
        return true;
    }

    void Projectile::onContactAdded(
        const JPH::Body& withBody, const JPH::ContactManifold& inManifold, JPH::ContactSettings& ioSettings)
    {
        // If inactive while still in simulation, skip all future contacts
        if (!isActive())
            return;

        osg::Vec3f mHitPointWorld = Misc::Convert::toOsg(inManifold.mBaseOffset);
        osg::Vec3f mHitNormalWorld = Misc::Convert::toOsg(inManifold.mWorldSpaceNormal);

        // If hit projectile, set that projectile as hit with me early at same hit point in world
        // Otherwise if water, we want to set the hit water flag
        switch (withBody.GetObjectLayer())
        {
            case Layers::PROJECTILE:
            {
                // Check UserData is non-zero before converting (it's set to 0 when object is being destroyed)
                uintptr_t userData = withBody.GetUserData();
                if (userData != 0)
                {
                    Projectile* target = Misc::Convert::toPointerFromUserData<Projectile>(userData);
                    if (target)
                        target->hit(getPhysicsBody(), mHitPointWorld, mHitNormalWorld);
                }
                break;
            }
            case Layers::WATER:
            {
                setHitWater();
                break;
            }
        }

        // Register hit of the target, with what kind of surface it was (water, terrain, another missile, world)
        if (isActive())
        {
            std::scoped_lock lock(mMutex);
            mHitType = getProjectileHitType(withBody.GetObjectLayer());
        }
        hit(withBody.GetID(), mHitPointWorld, mHitNormalWorld);
    }

    void Projectile::setVelocity(osg::Vec3f velocity)
    {
        PtrHolder::setVelocity(velocity);

        if (!getPhysicsBody().IsInvalid())
        {
            JPH::BodyInterface& bodyInterface = mTaskScheduler->getBodyInterface();
            bodyInterface.SetLinearVelocity(getPhysicsBody(), Misc::Convert::toJolt<JPH::Vec3>(velocity));
        }
    }

    void Projectile::hit(const JPH::BodyID target, osg::Vec3f pos, osg::Vec3f normal)
    {
        bool active = true;
        if (!mActive.compare_exchange_strong(active, false, std::memory_order_relaxed) || !active)
            return;

        std::scoped_lock lock(mMutex);
        mHitTarget = target;
        mHitPosition = pos;
        mHitNormal = normal;
    }

    MWWorld::Ptr Projectile::getTarget() const
    {
        assert(!mActive);
        void* uPtr = mTaskScheduler->getUserPointer(mHitTarget);
        if (uPtr != nullptr)
        {
            auto* target = reinterpret_cast<PtrHolder*>(uPtr);
            return target ? target->getPtr() : MWWorld::Ptr();
        }
        return MWWorld::Ptr();
    }

    MWWorld::Ptr Projectile::getCaster() const
    {
        return mCaster;
    }

    void Projectile::setCaster(const MWWorld::Ptr& caster)
    {
        mCaster = caster;
        mCasterColObj = [this, &caster]() -> const JPH::BodyID {
            JPH::BodyID invalid;
            const Actor* actor = mPhysics->getActor(caster);
            if (actor)
                return actor->getPhysicsBody();
            const Object* object = mPhysics->getObject(caster);
            if (object)
                return object->getPhysicsBody();
            return invalid;
        }();
    }

    void Projectile::setValidTargets(const std::vector<MWWorld::Ptr>& targets)
    {
        std::scoped_lock lock(mMutex);
        mValidTargets.clear();
        for (const auto& ptr : targets)
        {
            const auto* physicActor = mPhysics->getActor(ptr);
            if (physicActor)
                mValidTargets.push_back(physicActor->getPhysicsBody());
        }
    }

    bool Projectile::isValidTarget(const JPH::BodyID target) const
    {
        if (target.IsInvalid())
            return false;

        std::scoped_lock lock(mMutex);
        if (mCasterColObj == target)
            return false;

        if (mValidTargets.empty())
            return true;

        return std::any_of(
            mValidTargets.begin(), mValidTargets.end(), [target](const JPH::BodyID actor) { return target == actor; });
    }

}
