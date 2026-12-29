/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "DynamicObject.h"
#include "InstanceScript.h"
#include "Player.h"
#include "SpellAuras.h"

namespace CataclysmDungeons
{
namespace
{
enum StonecoreEncounters
{
    Corborus,
    Slabhide,
    Ozruk,
    Azil
};

enum StonecoreCreatures
{
    RockBorer        = 43917,
    ThrashingCharge  = 43743,
    Stalactite       = 43159,
    LavaFissure      = 43242,
    GravityWell      = 42499,
    DevoutFollower   = 42428,
    StonecoreSentry  = 42695
};

enum StonecoreSpells
{
    CrystalBarrage   = 86881,
    Submerge         = 81629,
    Charging         = 81828,
    FallingRock      = 80654,
    GroundSlam       = 78903,
    SpikeShield      = 78835,
    Shatter          = 78807,
    EnergyShield     = 79050,
    SeismicShard     = 80511
};

Tactic DodgeShatter(Player* bot, Creature* boss)
{
    // Melee need a head start to get beyond 15 yards before the cast lands.
    Aura* shield = boss->GetAura(SpikeShield);
    if (Casting(boss) == Shatter || (shield && shield->GetDuration() <= 1200))
    {
        if (bot->GetExactDist2d(boss) >= 17.0f)
            return Tactic::Hold();

        return Avoid(bot, { { boss->GetPosition(), 17.0f } });
    }

    if (Casting(boss) == GroundSlam)
    {
        if (!boss->HasInArc(float(M_PI), bot) || bot->GetExactDist2d(boss) >= 11.0f)
            return Tactic::Hold();

        return Avoid(bot, { { boss->GetPosition(), 11.0f } });
    }

    return {};
}

Tactic DodgeCorborus(Player* bot, Creature* boss)
{
    std::vector<Hazard> hazards;
    if (DynamicObject* barrage = boss->GetDynObject(CrystalBarrage))
        hazards.push_back({ barrage->GetPosition(), 6.5f });

    // The charge runs from the warning creature across the eruption point.
    if (Creature* lane = bot->FindNearestCreature(ThrashingCharge, 45.0f))
        if (Casting(lane) == Charging)
            for (float dist = 0.0f; dist <= 40.0f; dist += 4.0f)
            {
                float x = lane->GetPositionX() + dist * std::cos(lane->GetOrientation());
                float y = lane->GetPositionY() + dist * std::sin(lane->GetOrientation());
                hazards.push_back({ { x, y, lane->GetPositionZ() }, 4.0f + dist * 0.25f });
            }

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    if (boss->HasAura(Submerge) && !IsHealer(bot))
        if (Creature* borer = FindEnemy(bot, RockBorer, 25.0f))
            return Tactic::Focus(borer);

    return {};
}
}

Tactic Stonecore(Player* bot)
{
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (instance->GetBossState(Corborus) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Corborus))
            return DodgeCorborus(bot, boss);

    if (instance->GetBossState(Ozruk) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Ozruk))
            return DodgeShatter(bot, boss);

    if (instance->GetBossState(Slabhide) == IN_PROGRESS)
    {
        std::vector<Hazard> hazards;
        AddHazards(bot, hazards, LavaFissure, 6.5f);

        // The trigger itself is up in the ceiling. Use its shadow on the floor.
        std::vector<Creature*> rocks;
        bot->GetCreatureListWithEntryInGrid(rocks, Stalactite, 110.0f);
        for (Creature* rock : rocks)
            if (DynamicObject* shade = rock->GetDynObject(FallingRock))
                if (bot->GetExactDist2d(shade) < 15.0f)
                    hazards.push_back({ shade->GetPosition(), 3.5f });

        return Avoid(bot, hazards);
    }

    if (instance->GetBossState(Azil) == IN_PROGRESS)
    {
        Creature* boss = instance->GetCreature(Azil);
        if (!boss)
            return {};

        std::vector<Hazard> hazards;
        AddHazards(bot, hazards, GravityWell, 11.0f);
        if (DynamicObject* shard = boss->GetDynObject(SeismicShard))
            hazards.push_back({ shard->GetPosition(), 5.5f });

        if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
            return dodge;

        if (boss->HasAura(EnergyShield) && !IsHealer(bot))
            if (Creature* follower = FindEnemy(bot, DevoutFollower, 35.0f))
                return Tactic::Focus(follower);
    }
    else if (!IsTank(bot) && !IsHealer(bot) && instance->GetBossState(Slabhide) == DONE)
        if (Creature* sentry = FindEnemy(bot, StonecoreSentry, 30.0f))
            if (bot->IsInCombat() || (sentry->GetVictim() && bot->IsInPartyWith(sentry->GetVictim())))
                return Tactic::Focus(sentry);

    return {};
}
}
