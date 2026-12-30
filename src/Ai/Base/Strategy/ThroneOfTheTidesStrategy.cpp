/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "InstanceScript.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include <algorithm>

namespace CataclysmDungeons
{
namespace
{
enum TidesEncounters
{
    LadyNazjar,
    CommanderUlthok,
    MindbenderGhursha,
    Ozumat
};

enum TidesCreatures
{
    Geyser             = 40597,
    Waterspout         = 48571,
    HonorGuard         = 40633,
    TempestWitch       = 44404,
    DarkFissure        = 40784,
    EarthShards        = 45469,
    MindFog            = 40861,
    BlightPool         = 44801,
    DeepMurloc         = 44658,
    Mindlasher         = 44715,
    Behemoth           = 44648,
    FacelessSapper     = 44752
};

enum TidesSpells
{
    ShockBlast         = 76008,
    ChainLightning     = 75813,
    GuardEnrage        = 75998,
    CastDarkFissure    = 76047,
    UlthokEnrage       = 76100,
    LavaBolt           = 76171,
    Enslave            = 76207,
    AbsorbMagic        = 76307,
    BrainSpike         = 83915,
    ShadowBlast        = 83929
};

Tactic HandleNazjar(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, Geyser, 6.0f);
    AddHazards(bot, hazards, Waterspout, 5.0f);
    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    if (Casting(boss) == ShockBlast)
        return Interrupt(ai, boss);

    Creature* witch = FindEnemy(bot, TempestWitch, 65.0f);
    if (witch && Casting(witch) == ChainLightning)
        if (Tactic stop = Interrupt(ai, witch); stop.response != Response::None)
            return stop;

    Creature* guard = FindEnemy(bot, HonorGuard, 65.0f);
    if (guard)
        if (Tactic dispel = DispelBossAura(ai, guard, { GuardEnrage }, hazards); dispel.response != Response::None)
            return dispel;

    if (IsHealer(bot) || (!guard && !witch))
        return {};

    return Tactic::Focus(guard && (IsTank(bot) || !witch) ? guard : witch);
}

Tactic HandleUlthok(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    std::vector<Creature*> fissures;
    bot->GetCreatureListWithEntryInGrid(fissures, DarkFissure, 45.0f);
    for (Creature* fissure : fissures)
        if (fissure->IsAlive())
            hazards.push_back({ fissure->GetPosition(), 6.0f * fissure->GetObjectScale() + 1.5f });

    // A caster-front destination is at least one combat reach away.
    // Move the tank too, so Ulthok follows out of the expanding pool.
    if (Casting(boss) == CastDarkFissure)
    {
        Position impact = boss->GetPosition();
        impact.RelocateOffset({ std::max(7.0f, boss->GetCombatReach()), 0.0f, 0.0f });
        hazards.push_back({ impact, 8.0f });
    }

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    return DispelBossAura(ai, boss, { UlthokEnrage }, hazards);
}

Tactic HandleGhursha(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, EarthShards, 6.0f);
    AddHazards(bot, hazards, MindFog, 11.0f);
    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    // The vehicle changes from Erunak to a party member. Only attack
    // the current host while the parasite is attached and in control.
    if (Unit* host = boss->GetVehicleBase())
    {
        if (Casting(host) == LavaBolt)
            if (Tactic stop = Interrupt(ai, host); stop.response != Response::None)
                return stop;

        if (!IsHealer(bot) && bot->IsValidAttackTarget(host) &&
            (!host->IsPlayer() || (EncounterAura(host, Enslave) && host->HealthAbovePct(50))))
            return Tactic::Focus(host);
        return {};
    }

    if (Tactic purge = DispelBossAura(ai, boss, { AbsorbMagic }, hazards); purge.response != Response::None)
        return purge;

    if (!IsHealer(bot) && bot->IsValidAttackTarget(boss))
        return Tactic::Focus(boss);
    return {};
}

Tactic DefendNeptulon(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, BlightPool, 11.0f);
    Creature* brute = bot->FindNearestCreature(Behemoth, 70.0f);
    if (brute && brute->HasAura(ShadowBlast))
        hazards.push_back({ brute->GetPosition(), 7.0f });
    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    if (boss && bot->IsValidAttackTarget(boss))
        return IsHealer(bot) ? Tactic{} : Tactic::Focus(boss);

    Creature* caster = FindEnemy(bot, Mindlasher, 75.0f);
    if (caster && Casting(caster) == BrainSpike)
        if (Tactic stop = Interrupt(ai, caster); stop.response != Response::None)
            return stop;

    if (IsHealer(bot))
        return {};

    // The sappers channel on Neptulon without taking a player victim.
    if (Creature* sapper = bot->FindNearestCreature(FacelessSapper, 75.0f))
        if (bot->IsValidAttackTarget(sapper))
            return Tactic::Focus(sapper);

    if (caster)
        return Tactic::Focus(caster);
    if (Creature* murloc = FindEnemy(bot, DeepMurloc, 75.0f))
        return Tactic::Focus(murloc);
    if (brute && bot->IsValidAttackTarget(brute))
        return Tactic::Focus(brute);
    return {};
}
}

Tactic ThroneOfTheTides(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || bot->IsCharmed())
        return {};

    if (instance->GetBossState(LadyNazjar) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(LadyNazjar))
            return HandleNazjar(ai, boss);

    if (instance->GetBossState(CommanderUlthok) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(CommanderUlthok))
            return HandleUlthok(ai, boss);

    if (instance->GetBossState(MindbenderGhursha) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(MindbenderGhursha))
            return HandleGhursha(ai, boss);

    if (instance->GetBossState(Ozumat) == IN_PROGRESS)
        return DefendNeptulon(ai, instance->GetCreature(Ozumat));
    return {};
}
}
