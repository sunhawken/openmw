#include "difficultyscaling.hpp"

#include <components/settings/values.hpp>

#include "../mwbase/environment.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/ptr.hpp"

#include "actorutil.hpp"

namespace MWMechanics::BrutalDifficulty
{
    float currentTerm()
    {
        if (!Settings::game().mBrutalEnabled)
            return 0.f;
        return clampedTerm(Settings::game().mDifficulty);
    }

    float damageMultiplier(bool attackerIsPlayer, bool victimIsPlayer)
    {
        return damageMultiplierForTerm(currentTerm(), attackerIsPlayer, victimIsPlayer);
    }

    float aiReactivityScale()
    {
        const float t = currentTerm();
        return t >= 0.f ? (1.f + HardAiReactivityBonus * t) : (1.f + EasyAiReactivityReduction * t);
    }

    float aiChargeThresholdScale()
    {
        const float t = currentTerm();
        return t >= 0.f ? (1.f - HardAiChargeThresholdReduction * t) : (1.f - EasyAiChargeThresholdBonus * t);
    }

    float aiAttackCadenceScale()
    {
        const float t = currentTerm();
        return t >= 0.f ? (1.f - HardAiAttackCadenceReduction * t) : (1.f - EasyAiAttackCadenceBonus * t);
    }

    float aiGuardCooldownScale()
    {
        const float t = currentTerm();
        return t >= 0.f ? (1.f - HardAiCooldownReduction * t) : (1.f - EasyAiCooldownBonus * t);
    }

    float aiStaminaRegenScale()
    {
        const float t = currentTerm();
        return t >= 0.f ? (1.f + HardAiStaminaRegenBonus * t) : (1.f + EasyAiStaminaRegenReduction * t);
    }
}

float scaleDamage(float damage, const MWWorld::Ptr& attacker, const MWWorld::Ptr& victim)
{
    const MWWorld::Ptr& player = MWMechanics::getPlayer();
    if (Settings::game().mBrutalEnabled)
        return damage * MWMechanics::BrutalDifficulty::damageMultiplier(attacker == player, victim == player);

    static const float fDifficultyMult
        = MWBase::Environment::get().getESMStore()->get<ESM::GameSetting>().find("fDifficultyMult")->mValue.getFloat();

    const float difficultyTerm = 0.01f * Settings::game().mDifficulty;

    float x = 0;
    if (victim == player)
    {
        if (difficultyTerm > 0)
            x = fDifficultyMult * difficultyTerm;
        else
            x = difficultyTerm / fDifficultyMult;
    }
    else if (attacker == player)
    {
        if (difficultyTerm > 0)
            x = -difficultyTerm / fDifficultyMult;
        else
            x = fDifficultyMult * (-difficultyTerm);
    }

    damage *= 1 + x;
    return damage;
}
