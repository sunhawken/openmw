#ifndef OPENMW_MWPHYSICS_PROJECTILE_H
#define OPENMW_MWPHYSICS_PROJECTILE_H

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <osg/BoundingBox>
#include <osg/Vec3f>

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/BodyID.h>

#include <components/esm3/cellref.hpp>

#include "ptrholder.hpp"

namespace osg
{
    class Vec3f;
}

namespace JPH
{
    class Body;
}

namespace MWPhysics
{
    class PhysicsTaskScheduler;
    class PhysicsSystem;

    enum class ProjectileHitType
    {
        World,
        Terrain,
        Water,
        Projectile,
        Shield,
    };

    ProjectileHitType getProjectileHitType(int collisionGroup);

    struct ProjectileWaterProfile
    {
        float mLaunchSpeedScale = 0.60f;
        float mQuadraticDrag = 0.0060f;
        float mGravityScale = 0.25f;
        float mDropSpeed = 320.f;
    };

    struct UnderwaterAim
    {
        float mFlightTime;
        float mDrop;
    };

    UnderwaterAim predictUnderwaterAim(float distance, float launchSpeed, float airGravity, bool thrown);

    struct ProjectileMediumStep
    {
        osg::Vec3f mVelocity;
        osg::Vec3f mSweepVelocity;
        bool mInWater = false;
        bool mTouchedWater = false;
        bool mShouldDrop = false;
    };

    ProjectileWaterProfile getProjectileWaterProfile(bool thrown);

    ProjectileMediumStep stepProjectileInMedium(const osg::Vec3f& position, const osg::Vec3f& velocity,
        float duration, float airGravity, std::optional<float> waterHeight, bool thrown);

    float projectileKineticEnergyScale(float currentSpeed, float airLaunchSpeed, bool touchedWater);

    std::optional<osg::Vec3f> intersectWaterSurface(const osg::Vec3f& from, const osg::Vec3f& to, float waterHeight);

    // A raised shield as a set of world-space triangles; projectiles test it before the body behind it.
    struct ProjectileShield
    {
        struct Contact
        {
            float mFraction;
            osg::Vec3f mPoint;
            osg::Vec3f mNormal;
        };

        ESM::RefNum mActor;
        JPH::BodyID mCollider;
        osg::Vec3f mForward;
        osg::BoundingBox mBounds;
        std::vector<std::array<osg::Vec3f, 3>> mTriangles;

        std::optional<Contact> intersect(const osg::Vec3f& from, const osg::Vec3f& to, float limit) const;
    };

    class Projectile final : public PtrHolder
    {
    public:
        Projectile(const MWWorld::Ptr& caster, const osg::Vec3f& position, float radius,
            PhysicsTaskScheduler* scheduler, PhysicsSystem* physicssystem);
        ~Projectile() override;

        bool isActive() const { return mActive.load(std::memory_order_acquire); }

        MWWorld::Ptr getTarget() const;

        MWWorld::Ptr getCaster() const;
        void setCaster(const MWWorld::Ptr& caster);
        const JPH::BodyID getCasterCollisionObject() const { return mCasterColObj; }

        void setHitWater() { mHitWater = true; }

        bool getHitWater() const { return mHitWater.load(std::memory_order_acquire); }

        void hit(const JPH::BodyID target, osg::Vec3f pos, osg::Vec3f normal);

        void setValidTargets(const std::vector<MWWorld::Ptr>& targets);
        bool isValidTarget(const JPH::BodyID target) const;

        osg::Vec3f getHitPosition() const { return mHitPosition; }
        osg::Vec3f getHitNormal() const { return mHitNormal; }

        ProjectileHitType getHitType() const { return mHitType; }
        void setHitType(ProjectileHitType type) { mHitType = type; }

        void onContactAdded(const JPH::Body& withBody, const JPH::ContactManifold& inManifold,
            JPH::ContactSettings& ioSettings) override;
        bool onContactValidate(const JPH::Body& withBody) override;
        void setVelocity(osg::Vec3f velocity) override;

        osg::Vec3f getSimulationPosition() const override;

    private:
        std::atomic<bool> mHitWater;
        std::atomic<bool> mActive;
        MWWorld::Ptr mCaster;
        JPH::BodyID mCasterColObj;
        JPH::BodyID mHitTarget;
        osg::Vec3f mHitPosition;
        osg::Vec3f mHitNormal;
        ProjectileHitType mHitType = ProjectileHitType::World;

        std::vector<JPH::BodyID> mValidTargets;

        mutable std::mutex mMutex;

        PhysicsSystem* mPhysics;
        PhysicsTaskScheduler* mTaskScheduler;

        Projectile(const Projectile&);
        Projectile& operator=(const Projectile&);
    };

}

#endif
