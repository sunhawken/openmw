#ifndef OPENMW_MWMECHANICS_BRUTALMISSILEGUARD_H
#define OPENMW_MWMECHANICS_BRUTALMISSILEGUARD_H

#include <algorithm>
#include <cmath>
#include <limits>

namespace MWMechanics::BrutalMissileGuard
{
    constexpr double ReactionMin = .25;
    constexpr double ReactionMax = .45;
    constexpr double LowerDelay = .35;

    // Ray against a small padded body envelope, not a wide cone that includes
    // nearby opponents. Vector can be osg::Vec3f or a standalone model array.
    template <class Vector>
    bool aimsAtBody(const Vector& origin, const Vector& direction, const Vector& minimum, const Vector& maximum)
    {
        float near = 0.f;
        bool moving = false;
        float far = std::numeric_limits<float>::max();
        for (int axis = 0; axis < 3; ++axis)
        {
            if (!std::isfinite(origin[axis]) || !std::isfinite(direction[axis]))
                return false;
            if (std::abs(direction[axis]) < 1e-6f)
            {
                if (origin[axis] < minimum[axis] || origin[axis] > maximum[axis])
                    return false;
                continue;
            }
            moving = true;
            float first = (minimum[axis] - origin[axis]) / direction[axis];
            float last = (maximum[axis] - origin[axis]) / direction[axis];
            if (first > last)
                std::swap(first, last);
            near = std::max(near, first);
            far = std::min(far, last);
            if (near > far)
                return false;
        }
        return moving && far > 0.f;
    }

    struct State
    {
        double mAimedSince = -1.;
        double mReadyAt = 0.;
        double mLastAimedAt = -1e9;
        bool mReady = false;

        bool update(bool eligible, bool aimed, double now, double reaction)
        {
            if (!eligible)
            {
                *this = {};
                return false;
            }
            if (aimed)
            {
                if (mAimedSince < 0.)
                {
                    mAimedSince = now;
                    mReadyAt = now + std::clamp(reaction, ReactionMin, ReactionMax);
                }
                mLastAimedAt = now;
                mReady = mReady || now >= mReadyAt;
            }
            else if (!mReady || now - mLastAimedAt >= LowerDelay)
                *this = {};
            return mReady;
        }
    };
}

#endif
