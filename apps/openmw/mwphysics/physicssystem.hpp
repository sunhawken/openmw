#ifndef OPENMW_MWPHYSICS_PHYSICSSYSTEM_H
#define OPENMW_MWPHYSICS_PHYSICSSYSTEM_H

#include "../mwworld/detachedfragment.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <variant>

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/BodyID.h>
#include <Jolt/Physics/Body/MotionType.h>

#include <osg/BoundingBox>
#include <osg/Matrixf>
#include <osg/Quat>
#include <osg/Timer>
#include <osg/ref_ptr>

#include <components/vfs/pathutil.hpp>

#include "../mwworld/ptr.hpp"

#include "joltlisteners.hpp"
#include "collisiontype.hpp"
#include "raycasting.hpp"

namespace JPH
{
    class JobSystem;
    class TempAllocatorImpl;
    class PhysicsSystem;
    class BodyInterface;
    class BodyLockInterfaceLocking;
}

namespace osg
{
    class Group;
    class Object;
    class Stats;
}

namespace MWRender
{
    class Animation;
    class JoltDebugDrawer;
}

namespace Resource
{
    class PhysicsShapeManager;
    class ResourceSystem;
}

namespace SceneUtil
{
    class Skeleton;
}

namespace MWPhysics
{
    class CollisionShapeConfig;
    class MWWater;
    class HeightField;
    class Object;
    class DynamicObject;
    class Actor;
    class RagdollWrapper;
    class Ragdoll;
    class PhysicsTaskScheduler;
    class Projectile;
    enum ScriptedCollisionType : char;

    using ActorMap = std::unordered_map<const MWWorld::LiveCellRefBase*, std::shared_ptr<Actor>>;

    struct ContactPoint
    {
        MWWorld::Ptr mObject;
        osg::Vec3f mPoint;
        osg::Vec3f mNormal;
    };

    struct LOSRequest
    {
        LOSRequest(const std::weak_ptr<Actor>& a1, const std::weak_ptr<Actor>& a2);
        std::array<std::weak_ptr<Actor>, 2> mActors;
        std::array<const Actor*, 2> mRawActors;
        bool mResult;
        bool mStale;
        int mAge;
    };
    bool operator==(const LOSRequest& lhs, const LOSRequest& rhs) noexcept;

    struct ActorFrameData
    {
        ActorFrameData(Actor& actor, bool inert, bool waterCollision, float slowFall, float waterlevel, bool isPlayer);
        osg::Vec3f mPosition;
        osg::Vec3f mInertia;
        osg::Vec3f mExternalVelocity;
        osg::Vec3f mLocomotionVelocity;
        osg::Vec3f mSimulationVelocity;
        const bool mKineticMovement;
        const bool mBrutalSliding;
        const bool mBrutalSlideLow;
        const float mBrutalSlideFrictionBlend; // Active glide, then the phase-3 exit only.
        bool mBrutalSlideDownhill = false;
        osg::Vec3f mBrutalSlideGroundNormal;
        osg::Vec3f mBrutalSlideGroundPoint;
        float mSlideActorContactTime = 0.f;
        float mExternalImpactSpeed = 0.f;
        osg::Vec3f mExternalImpactPosition;
        osg::Vec3f mExternalImpactNormal;
        JPH::BodyID mExternalImpactObject;
        bool mIsOnGround;
        bool mIsOnSlope;
        bool mWalkingOnWater;
        const bool mInert;
        JPH::BodyID mStandingOn;
        JPH::BodyID mPhysicsBody;
        const float mSwimLevel;
        const float mSlowFall;
        osg::Vec2f mRotation;
        osg::Vec3f mMovement;
        osg::Vec3f mLastStuckPosition;
        const float mWaterlevel;
        float mHalfExtentsZ;
        float mOldHeight;
        unsigned int mStuckFrames;
        const bool mFlying;
        const bool mWasOnGround;
        const bool mIsAquatic;
        const bool mWaterCollision;
        const bool mSkipCollisionDetection;
        const bool mIsPlayer;
        JPH::ObjectLayer mCollisionMask;
    };

    struct WorldFrameData
    {
        WorldFrameData();
        bool mIsInStorm;
        osg::Vec3f mStormDirection;
    };

    // Bru 0.5 held/thrown object and impact data (shared with world, render and Lua code)
    struct HeldObjectInfo
    {
        osg::Vec3f halfExtents;
        float mass = 1.f;
        float radius = 4.f;
        bool dualGrip = false;
    };

    struct HeldObjectGrip
    {
        osg::Vec3f center, half, contact;
        int lengthAxis = 0;
        int depthAxis = 2;
        float span = 0.f;
        float thickness = 0.f;
        float shieldDepth = 0.f;
        // In model space, right hand first. The empty array is used for rim grips.
        std::array<osg::Vec3f, 2> shieldGrips{};
        std::array<float, 2> shieldGripRadii{};
        osg::Vec3f headForward, headUp;
        bool head = false;
        bool narrowEnd = false;
        bool dual = false;
        bool shaft = false;
        bool uprightShaft = false;
        bool shield = false;
        bool shieldStraps = false;
    };

    struct ThrownObjectHit
    {
        MWWorld::Ptr item;
        MWWorld::Ptr victim;
        MWWorld::Ptr attacker;
        osg::Vec3f hitPos;
        osg::Vec3f velocity;
        osg::Vec3f hitNormal;
        float mass = 1.f;
        bool adrenaline = false;
        int ragdollPart = -1;
    };

    struct DynamicObjectImpact
    {
        MWWorld::Ptr item;
        osg::Vec3f position;
        osg::Vec3f normal;
        float speed = 0.f;
    };

    struct ThrownObjectHitResult
    {
        bool applied = false;
        bool headHit = false;
        bool knockedDown = false;
        float damage = 0.f;
        std::string reaction;
    };

    struct ProjectileShield;

    template <class Ptr, class FrameData>
    class SimulationImpl
    {
    public:
        explicit SimulationImpl(const std::weak_ptr<Ptr>& ptr, FrameData&& data)
            : mPtr(ptr)
            , mData(data)
        {
        }

        std::optional<std::pair<std::shared_ptr<Ptr>, std::reference_wrapper<FrameData>>> lock()
        {
            if (auto locked = mPtr.lock())
                return { { std::move(locked), std::ref(mData) } };
            return std::nullopt;
        }

    private:
        std::weak_ptr<Ptr> mPtr;
        FrameData mData;
    };

    using ActorSimulation = SimulationImpl<Actor, ActorFrameData>;
    using Simulation = std::variant<ActorSimulation>;

    class PhysicsSystem : public RayCastingInterface
    {
    public:
        PhysicsSystem(Resource::ResourceSystem* resourceSystem, osg::ref_ptr<osg::Group> parentNode);
        virtual ~PhysicsSystem();

        Resource::PhysicsShapeManager* getShapeManager();

        void enableWater(float height);
        void setWaterHeight(float height);
        void disableWater();

        void addObject(const MWWorld::Ptr& ptr, VFS::Path::NormalizedView mesh, osg::Quat rotation,
            int collisionType = Layers::WORLD);
        void addDynamicObject(const MWWorld::Ptr& ptr, VFS::Path::NormalizedView mesh, osg::Quat rotation, float mass);
        void addActor(const MWWorld::Ptr& ptr, VFS::Path::NormalizedView mesh);

        int addProjectile(
            const MWWorld::Ptr& caster, const osg::Vec3f& position, VFS::Path::NormalizedView mesh, bool computeRadius);
        void setCaster(int projectileId, const MWWorld::Ptr& caster);
        void removeProjectile(const int projectileId);

        void updatePtr(const MWWorld::Ptr& old, const MWWorld::Ptr& updated);

        Actor* getActor(const MWWorld::Ptr& ptr);
        const Actor* getActor(const MWWorld::ConstPtr& ptr) const;

        const Object* getObject(const MWWorld::ConstPtr& ptr) const;

        DynamicObject* getDynamicObject(const MWWorld::Ptr& ptr);
        const DynamicObject* getDynamicObject(const MWWorld::ConstPtr& ptr) const;

        Projectile* getProjectile(int projectileId) const;

        // Object, DynamicObject, or Actor
        void remove(const MWWorld::Ptr& ptr);

        void updateScale(const MWWorld::Ptr& ptr);
        void updateRotation(const MWWorld::Ptr& ptr, osg::Quat rotate);
        void updatePosition(const MWWorld::Ptr& ptr);

        void addHeightField(const float* heights, int x, int y, int size, int verts, float minH, float maxH,
            const osg::Object* holdObject);

        void removeHeightField(int x, int y);

        const HeightField* getHeightField(int x, int y) const;

        bool toggleCollisionMode();

        /// Determine new position based on all queued movements, then clear the list.
        void stepSimulation(
            float dt, bool skipSimulation, osg::Timer_t frameStart, unsigned int frameNumber, osg::Stats& stats);

        /// Apply new positions to actors
        void moveActors();
        /// Apply new positions to dynamic objects (from Jolt simulation)
        void moveDynamicObjects();
        // contactOrigin: where the blow lands (world space); the impulse then also spins the prop
        void applyObjectImpulse(const MWWorld::Ptr& ptr, const osg::Vec3f& impulse, float mass,
            const std::optional<osg::Vec3f>& contactOrigin = std::nullopt);
        float getDynamicMass(const MWWorld::ConstPtr& ptr) const;

        std::optional<float> getWaterHeight() const
        {
            return mWaterEnabled ? std::optional<float>(mWaterHeight) : std::nullopt;
        }
        // Raised shields for this frame; flying projectiles test them before the bodies behind
        void setProjectileShields(std::shared_ptr<const std::vector<ProjectileShield>> shields)
        {
            mProjectileShields = std::move(shields);
        }

        // Held objects (Bru 0.5 object grabbing): items and severed fragments carried in the hands
        bool canHoldObject(const MWWorld::ConstPtr& ptr) const;
        std::vector<std::pair<osg::Vec3f, osg::Vec3f>> getDynamicPropPromotionBoxes(float dt) const;
        bool promoteSleepingProp(const MWWorld::Ptr& ptr);
        bool wakeDynamicProp(const MWWorld::Ptr& ptr);
        std::pair<MWWorld::Ptr, unsigned> findDetachedGrabFragment(
            const MWWorld::Ptr& player, const osg::Vec3f& from, const osg::Vec3f& to) const;
        bool holdObject(const MWWorld::Ptr& ptr, const MWWorld::Ptr& holder, HeldObjectInfo* info = nullptr,
            unsigned fragment = 0);
        const HeldObjectGrip& getHeldGrip() const { return mHeldGrip; }
        const osg::Matrixf& getHeldPickupTransform() const { return mHeldPickupTransform; }
        unsigned getHeldFragment() const { return mHeldFragment; }
        void poseHeldFragment(MWRender::Animation& animation) const;
        void placeHeldObject(const osg::Vec3f& origin, const osg::Quat& rotation, float duration);
        float sweepHeldObject(const osg::Vec3f& from, const osg::Vec3f& to, const osg::Quat& rotation) const;
        bool heldObjectPoseClear(const osg::Vec3f& origin, const osg::Quat& rotation, const osg::Vec3f& eye) const;
        bool releaseHeldObject(const MWWorld::Ptr& holder, const osg::Vec3f& eyePos, const osg::Vec3f& throwDir,
            float throwSpeed, bool adrenaline);
        bool settleHeldObjectForTransition(const MWWorld::Ptr& holder, osg::Vec3f& outOrigin, osg::Quat& outRotation,
            unsigned& outFragment);
        void clearHeldObject();
        bool hasHeldObject() const;
        MWWorld::Ptr getHeldObject() const;
        std::vector<ThrownObjectHit> takeThrownObjectHits();
        std::vector<DynamicObjectImpact> takeDynamicImpacts();
        ThrownObjectHitResult applyNpcThrownHit(const ThrownObjectHit& hit);

        // Detached fragments (severed heads, limbs, bisected halves)
        float getMinDetachedFragmentDistance(const MWWorld::Ptr& ptr, const osg::Vec3f& from) const;
        MWWorld::DetachedFragmentValues getDetachedFragmentDistances(
            const MWWorld::Ptr& ptr, const osg::Vec3f& from) const;

        // Ragdoll hits (Bru 0.5 corpse contacts)
        bool applyNpcRagdollKick(const MWWorld::Ptr& ptr, const osg::Vec3f& velocity, const osg::Vec3f& point);
        bool applyNpcMeleeLedgePush(const MWWorld::Ptr& ptr, const osg::Vec3f& velocity, const MWWorld::Ptr& attacker);
        bool isNpcGroundedRagdoll(const MWWorld::Ptr& ptr) const;
        bool applyNpcRagdollGroundFinisherImpulse(
            const MWWorld::Ptr& ptr, const osg::Vec3f& point, float strength, bool pullOut);
        bool applyMeleeRagdollHit(const MWWorld::Ptr& attacker, const MWWorld::Ptr& weapon, int attackType,
            float attackStrength, bool charged, bool weak, bool slashRight, const osg::Vec3f& origin,
            const osg::Vec3f& forward, float reach);
        bool applyProjectileRagdollHit(const MWWorld::Ptr& target, const osg::Vec3f& hitPosition,
            const osg::Vec3f& velocity, const MWWorld::Ptr& projectile);
        void addReleasedEquipment(const MWWorld::Ptr& ptr);
        void initializeReleasedEquipment(const MWWorld::Ptr& item, const MWWorld::Ptr& actor,
            const osg::Vec3f& linear, const osg::Vec3f& angular);
        bool getRagdollEquipmentFrame(const MWWorld::Ptr& actor, bool left,
            osg::Matrixf& frame, osg::Vec3f& linear, osg::Vec3f& angular) const;
        std::vector<osg::Vec3f> getReleasedEquipmentState(const MWWorld::Ptr& item) const;
        // How a ragdoll comes about: a death, or a corpse restored from a save (with its saved pose, without
        // one, or with one that no longer fits the model)
        enum class RagdollSpawn
        {
            Death,
            SavedPose,
            MissingPose,
            RejectedPose
        };
        void createNpcRagdoll(const MWWorld::Ptr& ptr, const std::map<std::string, osg::Matrixf, std::less<>>& bones,
            const osg::Vec3f& kick, const std::optional<osg::Vec3f>& contact = std::nullopt,
            RagdollSpawn spawn = RagdollSpawn::Death);
        void stopNpcRagdoll(const MWWorld::Ptr& ptr);
        bool detachNpcRagdollHead(const MWWorld::Ptr& ptr, const osg::Vec3f& cutVelocity,
            const osg::Vec3f& headAngularImpulse, bool corpseCut = false);
        bool detachNpcRagdollTorso(const MWWorld::Ptr& ptr, const osg::Vec3f& cutVelocity,
            const osg::Vec3f& upperSeparation, const std::string& savedPose = {}, bool corpseCut = false);
        std::string getNpcBisectionPoseData(const MWWorld::Ptr& ptr) const;
        bool detachNpcRagdollLimbs(const MWWorld::Ptr& ptr, unsigned mask,
            const osg::Vec3f& cutVelocity, const std::string& savedPose = {});
        std::string getNpcLimbSeveringPoseData(const MWWorld::Ptr& ptr) const;
        unsigned getNpcSeveredLimbsMask(const MWWorld::Ptr& ptr) const;
        void moveNpcRagdolls(float duration);
        // Called after OSG has evaluated this frame's animation controllers.
        void sampleNpcRagdollAnimation(float duration);
        bool applyNpcKick(const MWWorld::Ptr& ptr, const osg::Vec3f& kick, const MWWorld::Ptr& attacker, bool continuing = false,
            bool knockDown = false, bool slideTrip = false);
        bool applyNpcSuperKick(const MWWorld::Ptr& ptr, const osg::Vec3f& velocity,
            const MWWorld::Ptr& attacker, std::uint64_t kickId);
        std::map<std::string, double> getNpcSuperKickState(const MWWorld::Ptr& ptr) const;
        std::vector<osg::Vec3f> getNpcRagdollDynamics(const MWWorld::Ptr& ptr) const;
        std::vector<osg::Vec3f> getNpcRagdollState(const MWWorld::Ptr& ptr) const;
        std::map<std::string, double> getNpcRagdollEnhancementState(const MWWorld::Ptr& ptr) const;
        bool applyNpcRagdollImpact(const MWWorld::Ptr& ptr, std::size_t part, const osg::Vec3f& point,
            const osg::Vec3f& impulse, std::uint64_t id);
        // Kicks the nearest reachable ragdoll part (body or severed head). Returns the corpse,
        // or an empty Ptr; headHit reports a severed head.
        MWWorld::Ptr kickNpcRagdoll(const osg::Vec3f& origin, const osg::Vec3f& forward, float reach,
            float minimumDot, const osg::Vec3f& velocity, bool& headHit, osg::Vec3f& hitPoint, std::size_t& hitPart);
        void debugDraw();

        std::vector<MWWorld::Ptr> getCollisions(const MWWorld::ConstPtr& ptr, int collisionGroup,
            int collisionMask) const; ///< get handles this object collides with
        std::vector<ContactPoint> getCollisionsPoints(
            const MWWorld::ConstPtr& ptr, int collisionGroup, int collisionMask) const;
        osg::Vec3f traceDown(const MWWorld::Ptr& ptr, const osg::Vec3f& position, float maxHeight);
        void optimize();

        // Batch operations for efficient bulk body management during cell loading/unloading
        void beginBatchAdd();
        void endBatchAdd();
        void queueBodyRemoval(const MWWorld::Ptr& ptr);
        void queueHeightFieldRemoval(int x, int y);
        void flushBodyRemovals();

        /// @param ignore Optional, a list of Ptr to ignore in the list of results. targets are actors to filter for,
        /// ignoring all other actors.
        RayCastingResult castRay(const osg::Vec3f& from, const osg::Vec3f& to,
            const std::vector<MWWorld::ConstPtr>& ignore = {}, const std::vector<MWWorld::Ptr>& targets = {},
            int mask = CollisionMask_Default, int group = 0xff) const override;
        using RayCastingInterface::castRay;

        RayCastingResult castSphere(const osg::Vec3f& from, const osg::Vec3f& to, float radius,
            int mask = CollisionMask_Default, int group = 0xff) const override;

        /// Return true if actor1 can see actor2.
        bool getLineOfSight(const MWWorld::ConstPtr& actor1, const MWWorld::ConstPtr& actor2) const override;

        bool isOnGround(const MWWorld::Ptr& actor);

        bool canMoveToWaterSurface(const MWWorld::ConstPtr& actor, const float waterlevel);

        /// Get physical half extents (scaled) of the given actor.
        osg::Vec3f getHalfExtents(const MWWorld::ConstPtr& actor) const;

        /// Get physical half extents (not scaled) of the given actor.
        osg::Vec3f getOriginalHalfExtents(const MWWorld::ConstPtr& actor) const;

        /// @see MWPhysics::Actor::getRenderingHalfExtents
        osg::Vec3f getRenderingHalfExtents(const MWWorld::ConstPtr& actor) const;

        /// Get the position of the collision shape for the actor. Use together with getHalfExtents() to get the
        /// collision bounds in world space.
        /// @note The collision shape's origin is in its center, so the position returned can be described as center of
        /// the actor collision box in world space.
        osg::Vec3f getCollisionObjectPosition(const MWWorld::ConstPtr& actor) const;

        /// Get bounding box in world space of the given object.
        osg::BoundingBox getBoundingBox(const MWWorld::ConstPtr& object) const;

        /// Queues velocity movement for a Ptr. If a Ptr is already queued, its velocity will
        /// be overwritten. Valid until the next call to stepSimulation
        void queueObjectMovement(const MWWorld::Ptr& ptr, const osg::Vec3f& velocity);

        /// Clear the queued movements list without applying.
        /// Also clears all simulation buffers and standing-on references.
        void clearQueuedMovement();

        /// Synchronize any pending physics simulation results.
        /// Call this before removing objects to ensure stale body IDs are not used.
        void syncSimulation();

        /// Return true if \a actor has been standing on \a object in this frame
        /// This will trigger whenever the object is directly below the actor.
        /// It doesn't matter if the actor is stationary or moving.
        bool isActorStandingOn(const MWWorld::Ptr& actor, const MWWorld::ConstPtr& object) const;

        /// Get the handle of all actors standing on \a object in this frame.
        void getActorsStandingOn(const MWWorld::ConstPtr& object, std::vector<MWWorld::Ptr>& out) const;

        /// Return true if an object of the given type has collided with this object
        bool isObjectCollidingWith(const MWWorld::ConstPtr& object, ScriptedCollisionType type) const;

        /// Get the handle of all actors colliding with \a object in this frame.
        void getActorsCollidingWith(const MWWorld::ConstPtr& object, std::vector<MWWorld::Ptr>& out) const;

        bool toggleDebugRendering();

        void reportCollision(const osg::Vec3f& position, const osg::Vec3f& normal);

        /// Mark the given object as a 'non-solid' object. A non-solid object means that
        /// \a isOnSolidGround will return false for actors standing on that object.
        void markAsNonSolid(const MWWorld::ConstPtr& ptr);

        bool isOnSolidGround(const MWWorld::Ptr& actor) const;

        template <class Function>
        void forEachAnimatedObject(Function&& function) const
        {
            std::for_each(mAnimatedObjects.begin(), mAnimatedObjects.end(), function);
        }

        bool isAreaOccupiedByOtherActor(
            const MWWorld::LiveCellRefBase* actor, const osg::Vec3f& position, float radius) const;

        void reportStats(unsigned int frameNumber, osg::Stats& stats) const;

        inline const JPH::BodyLockInterfaceLocking& getBodyLockInterface() const;

        const JPH::BodyInterface& getBodyInterface() const;

        float mPhysicsDt;

        // Grab/hold functionality for dynamic objects (Oblivion/Skyrim style)
        // Returns true if successfully started grabbing an object
        bool grabObject(const osg::Vec3f& rayStart, const osg::Vec3f& rayDir, float maxDistance);
        // Release the currently held object (with optional throw velocity)
        void releaseGrabbedObject(const osg::Vec3f& throwVelocity = osg::Vec3f());
        // Update the held object's target position (call every frame while holding)
        void updateGrabbedObject(const osg::Vec3f& targetPosition);
        // Check if we're currently holding an object
        bool isGrabbingObject() const { return mGrabbedObject != nullptr || mGrabbedRagdoll != nullptr; }
        // Get the currently grabbed object
        MWWorld::Ptr getGrabbedObject() const;
        // Get grab distance from camera
        float getGrabDistance() const { return mGrabDistance; }

        // Ragdoll grabbing - grab a specific body part of a ragdoll
        // Returns true if successfully started grabbing a ragdoll body
        bool grabRagdoll(const osg::Vec3f& rayStart, const osg::Vec3f& rayDir, float maxDistance);
        // Release the currently grabbed ragdoll body
        void releaseGrabbedRagdoll(const osg::Vec3f& throwVelocity = osg::Vec3f());
        // Update the grabbed ragdoll body's target position
        void updateGrabbedRagdoll(const osg::Vec3f& targetPosition);
        // Check if we're currently grabbing a ragdoll
        bool isGrabbingRagdoll() const { return mGrabbedRagdoll != nullptr; }
        // Get the ptr of the grabbed ragdoll's actor
        MWWorld::Ptr getGrabbedRagdollPtr() const;

        // Apply melee hit impulse to dynamic objects in a cone
        // Used when weapons swing to push nearby objects
        void applyMeleeHitToDynamicObjects(const osg::Vec3f& origin, const osg::Vec3f& direction,
            float reach, float attackStrength);

        // Push dynamic objects that actors are colliding with
        // Called each frame to make actors push items when walking into them
        void pushDynamicObjectsFromActors();

        // Ragdoll physics for dead actors
        // Activates ragdoll physics for a dead actor, replacing their kinematic body
        // @param ptr The dead actor
        // @param skeleton The actor's skeleton for bone mapping
        // @param hitImpulse Optional impulse from the killing blow
        void activateRagdoll(const MWWorld::Ptr& ptr, SceneUtil::Skeleton* skeleton,
            const osg::Vec3f& hitImpulse = osg::Vec3f());

        // Remove a ragdoll when the actor is removed from the world
        void removeRagdoll(const MWWorld::Ptr& ptr);

        // Get the ragdoll for an actor (nullptr if not ragdolled)
        RagdollWrapper* getRagdoll(const MWWorld::Ptr& ptr);
        const RagdollWrapper* getRagdoll(const MWWorld::ConstPtr& ptr) const;

        // Update all ragdoll bone transforms (call after physics step)
        void updateRagdolls();

        // Check if an actor has an active ragdoll
        bool hasRagdoll(const MWWorld::ConstPtr& ptr) const;

        // Access to Jolt physics system for constraint management
        JPH::PhysicsSystem* getJoltSystem() { return mPhysicsSystem.get(); }

    private:
        void updateWater();
        void updateDynamicObjectWaterZones();
        void updatePtrHolders();

        bool applyNpcKickImpl(const MWWorld::Ptr& ptr, const osg::Vec3f& kick, const MWWorld::Ptr& attacker,
            bool continuing, bool knockDown, bool superKick, bool slideTrip = false);
        void processSuperKickContacts();

        void prepareSimulation(bool willSimulate, std::vector<Simulation>& simulations);

        // NOTE: These are unique_ptr to ensure they are created AFTER Jolt is initialized
        // (after RegisterDefaultAllocator, Factory creation, and RegisterTypes are called)
        std::unique_ptr<JoltContactListener> mContactListener;
        std::unique_ptr<JoltBPLayerInterface> mBPLayerInterface;
        std::unique_ptr<JoltObjectVsBroadPhaseLayerFilter> mObjectVsBPLayerFilter;
        std::unique_ptr<JoltObjectLayerPairFilter> mObjectVsObjectLayerFilter;

        std::unique_ptr<JPH::PhysicsSystem> mPhysicsSystem;
        std::unique_ptr<PhysicsTaskScheduler> mTaskScheduler;
        std::unique_ptr<JPH::TempAllocatorImpl> mMemoryAllocator;
        std::unique_ptr<JPH::JobSystem> mPhysicsJobSystem;
        std::unique_ptr<Resource::PhysicsShapeManager> mShapeManager;
        std::unique_ptr<CollisionShapeConfig> mCollisionShapeConfig;
        Resource::ResourceSystem* mResourceSystem;

        using ObjectMap = std::unordered_map<const MWWorld::LiveCellRefBase*, std::shared_ptr<Object>>;
        struct PushRagdoll { float age=0.f, settled=0.f, peakZ=0.f, previousZ=0.f, downSpeed=0.f, unsupported=0.f;
            bool landed=false, supported=false, knockDown=false; MWWorld::Ptr attacker; };
        std::unordered_map<const MWWorld::LiveCellRefBase*, PushRagdoll> mPushRagdolls;
        struct SuperKickSource
        {
            MWWorld::Ptr attacker;
            std::uint64_t kickId = 0;
            unsigned knockdowns = 0, rejectedContacts = 0;
        };
        std::unordered_map<const MWWorld::LiveCellRefBase*, SuperKickSource> mSuperKickSources;
        std::unordered_map<const MWWorld::LiveCellRefBase*, std::uint64_t> mSuperKickVictims;
        // Accepted nonces remain consumed when a source recovers or is removed;
        // replaying the queued action must never create another powered launch.
        std::unordered_set<std::uint64_t> mSuperKickIds;
        struct KickWatch { MWWorld::Ptr actor, attacker; osg::Vec3f direction; float age=0.f; float lift=0.f; };
        std::unordered_map<const MWWorld::LiveCellRefBase*, KickWatch> mKickWatches;
        ObjectMap mObjects;
        std::unordered_map<const MWWorld::LiveCellRefBase*, std::unique_ptr<Ragdoll>> mBrutalRagdolls;

        // Held object state (Jolt): the item's (or fragment's) bodies are kinematic while held
        struct HeldBody
        {
            JPH::BodyID body;
            osg::Matrixf relative; // body pose relative to the held root body
            JPH::ObjectLayer layer = 0;
            JPH::EMotionType motion = JPH::EMotionType::Dynamic;
        };
        std::vector<HeldBody> mHeldBodies;
        MWWorld::Ptr mHeldObject;
        unsigned mHeldFragment = 0;
        float mHeldMass = 1.f;
        bool mHeldPoseReady = false;
        osg::Vec3f mHeldVelocity, mHeldLastCenter;
        HeldObjectGrip mHeldGrip;
        osg::Matrixf mHeldPickupTransform;
        osg::Vec3f mHeldCenterOffset; // body center relative to the item origin, in the item frame
        // Thrown objects in flight, swept every frame for the actors and corpses they strike
        struct FlyingObject
        {
            MWWorld::Ptr item;
            MWWorld::Ptr owner;
            JPH::BodyID body;
            osg::Vec3f previous, lastVelocity;
            float age = 0.f, mass = 1.f, lastSpeed = 0.f;
            bool adrenaline = false;
            std::vector<const MWWorld::LiveCellRefBase*> struck;
        };
        std::vector<FlyingObject> mFlyingObjects;
        std::vector<ThrownObjectHit> mThrownObjectHits;
        std::vector<DynamicObjectImpact> mDynamicImpacts;
        std::shared_ptr<const std::vector<ProjectileShield>> mProjectileShields;
        void applyObjectImpulseImpl(const MWWorld::Ptr& ptr, const osg::Vec3f& impulse, float mass);
        void updateFlyingObjects(float duration);
        void updateProjectileShields(float duration);
        void restoreHeldBodies(const osg::Vec3f& linear, const osg::Vec3f& angular);
        std::string chooseThrownReaction(const MWWorld::Ptr& ptr, const MWWorld::Ptr& attacker,
            const osg::Vec3f& hitPos, const osg::Vec3f& direction) const;
        struct RagdollAnimationSample
        {
            std::map<std::string, osg::Matrixf, std::less<>> bones;
            std::map<std::string, std::pair<osg::Vec3f, osg::Vec3f>, std::less<>> motion;
            osg::Vec3f renderedRootPosition;
            float deadAge = 0.f;
        };
        std::unordered_map<const MWWorld::LiveCellRefBase*, RagdollAnimationSample> mRagdollAnimation;

        using DynamicObjectMap = std::unordered_map<const MWWorld::LiveCellRefBase*, std::shared_ptr<DynamicObject>>;
        DynamicObjectMap mDynamicObjects;

        std::map<Object*, bool> mAnimatedObjects; // stores pointers to elements in mObjects

        ActorMap mActors;

        using ProjectileMap = std::map<int, std::shared_ptr<Projectile>>;
        ProjectileMap mProjectiles;

        using HeightFieldMap = std::map<std::pair<int, int>, std::unique_ptr<HeightField>>;
        HeightFieldMap mHeightFields;

        bool mDebugDrawEnabled;

        float mTimeAccum;

        unsigned int mProjectileId;

        float mTimeAccumJolt = 0.0f;
        float mWaterHeight;
        bool mWaterEnabled;

        std::unique_ptr<MWWater> mWaterInstance;

        std::unique_ptr<MWRender::JoltDebugDrawer> mJoltDebugDrawer;

        osg::ref_ptr<osg::Group> mParentNode;

        std::size_t mSimulationsCounter = 0;
        std::array<std::vector<Simulation>, 2> mSimulations;
        std::vector<std::pair<MWWorld::Ptr, osg::Vec3f>> mActorsPositions;

        PhysicsSystem(const PhysicsSystem&);
        PhysicsSystem& operator=(const PhysicsSystem&);

        // Grab/hold state for dynamic objects
        DynamicObject* mGrabbedObject = nullptr;
        float mGrabDistance = 150.0f;  // Distance from camera to hold object
        osg::Vec3f mGrabTargetPosition;

        // Grab/hold state for ragdolls
        RagdollWrapper* mGrabbedRagdoll = nullptr;
        int mGrabbedRagdollBodyIndex = -1;  // Which body part is being grabbed

        // Batch removal queues
        std::vector<const MWWorld::LiveCellRefBase*> mPendingObjectRemovals;
        std::vector<const MWWorld::LiveCellRefBase*> mPendingDynamicRemovals;
        std::vector<const MWWorld::LiveCellRefBase*> mPendingActorRemovals;
        std::vector<const MWWorld::LiveCellRefBase*> mPendingRagdollRemovals;
        std::vector<std::pair<int, int>> mPendingHeightFieldRemovals;

        // Ragdoll storage for dead actors
        using RagdollMap = std::unordered_map<const MWWorld::LiveCellRefBase*, std::shared_ptr<RagdollWrapper>>;
        RagdollMap mRagdolls;
        static constexpr int sMaxActiveRagdolls = 20;  // Performance limit
    };
}

#endif
