/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "SpellAuraEffects.h"
#include "SpellAuras.h"
#include <algorithm>
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
enum KeepEncounters
{
    Ashbury,
    Silverlaine,
    Springvale,
    Walden,
    Godfrey
};

enum KeepSpells
{
    PainAndSuffering    = 93581,
    StayOfExecution     = 93468,
    CursedVeil          = 93956,
    UnholyEmpowerment   = 93844,
    ShieldOfPerfidious  = 93693,
    ToxicCoagulant      = 93572,
    ToxicCatalyst       = 93573,
    CoagulantDebuff     = 93617,
    PistolBarrage       = 93520,
    CursedBullets       = 93629
};

enum KeepCreatures
{
    TormentedOfficer    = 50615,
    WailingGuardsman    = 50613,
    Desecration         = 50503,
    MysteryToxin        = 50522
};

Tactic CleanseParty(PlayerbotAI* ai, uint32 spellId)
{
    Player* bot = ai->GetBot();
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (ally->IsAlive() && EncounterAura(ally, spellId))
            {
                // Despite its name Silverlaine's heroic veil is a magic debuff.
                Tactic cleanse = spellId == CursedVeil ? DispelAlly(ai, ally) : CastAvailable(ai, ally, { 475, 2782, 51886 });
                if (cleanse.response != Response::None)
                    return cleanse;
            }

    return {};
}

Tactic HandleSpringvale(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, Desecration, 9.0f);
    if (Casting(boss) == ShieldOfPerfidious)
        if (Tactic side = StepAside(bot, boss, float(M_PI / 2), 20.0f, hazards, 12.0f); side.response != Response::None)
            return side;

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    Creature* target = nullptr;
    for (uint32 entry : { WailingGuardsman, TormentedOfficer })
    {
        std::vector<Creature*> guards;
        bot->GetCreatureListWithEntryInGrid(guards, entry, 50.0f);
        for (Creature* guard : guards)
        {
            if (!guard->IsAlive() || !guard->IsInCombat() || !bot->IsValidAttackTarget(guard))
                continue;

            if (Casting(guard) == UnholyEmpowerment)
                if (Tactic stop = Interrupt(ai, guard); stop.response != Response::None)
                    return stop;

            if (!target || guard->GetHealthPct() < target->GetHealthPct())
                target = guard;
        }
    }

    // Leave Springvale in the hall. Chasing his reinforcements through
    // the doors can enrage him.
    if (target && !IsHealer(bot) && !IsTank(bot))
        return Tactic::Focus(target);

    return {};
}

Tactic HandleWalden(Player* bot, Creature* boss)
{
    Creature* cloud = boss->FindNearestCreature(MysteryToxin, 45.0f);
    if (!cloud)
        return {};

    // The red toxin only hits moving players. Cancel a movement that
    // started before the cloud spawned, then stay put for its pulses.
    if (cloud->HasAura(ToxicCatalyst))
        return bot->isMoving() ? Tactic{ Response::Stop, {}, {} } : Tactic::Hold();

    // Step around Walden during green pulses. Between pulses allow
    // stationary spells, especially heals.
    if (AuraEffect* pulse = cloud->GetAuraEffect(ToxicCoagulant, EFFECT_0))
        if (pulse->GetPeriodicTimer() < 900 || bot->HasAura(CoagulantDebuff))
        {
            float radius = std::clamp(boss->GetExactDist2d(bot), 5.0f, 10.0f);
            for (float turn : { 1.5f, -1.5f, 2.4f })
            {
                float angle = boss->GetAngle(bot) + turn;
                Position dest{ boss->GetPositionX() + std::cos(angle) * radius,
                    boss->GetPositionY() + std::sin(angle) * radius, boss->GetPositionZ() };
                if (Tactic step = TakeCover(bot, dest); step.response == Response::Move)
                    return step;
            }
        }

    return {};
}
}

Tactic ShadowfangKeep(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (instance->GetBossState(Ashbury) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Ashbury))
        {
            if (Casting(boss) == PainAndSuffering)
                return Interrupt(ai, boss);

            // After Asphyxiate give the party a healing tick before
            // interrupting the rest of the channel.
            if (Aura* stay = EncounterAura(boss, StayOfExecution))
                if (stay->GetMaxDuration() - stay->GetDuration() >= 1000)
                    return Interrupt(ai, boss);
        }

    if (instance->GetBossState(Silverlaine) == IN_PROGRESS)
        return CleanseParty(ai, CursedVeil);

    if (instance->GetBossState(Springvale) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Springvale))
            return HandleSpringvale(ai, boss);

    if (instance->GetBossState(Walden) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Walden))
            return HandleWalden(bot, boss);

    if (instance->GetBossState(Godfrey) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Godfrey))
        {
            if (Casting(boss) == PistolBarrage || boss->HasAura(PistolBarrage))
                if (Tactic dodge = StepAside(bot, boss, float(M_PI / 3), 60.0f); dodge.response != Response::None)
                    return dodge;

            if (Casting(boss) == CursedBullets)
                if (Tactic stop = Interrupt(ai, boss); stop.response != Response::None)
                    return stop;

            return CleanseParty(ai, CursedBullets);
        }

    return {};
}
}
