/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "CreatureAI.h"
#include "DynamicObject.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LastSpellCastValue.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellMgr.h"
#include "WorldSession.h"
#include <chrono>
#include <ctime>

namespace CataclysmDungeons
{
namespace
{
enum PinnacleEncounters
{
    Ertan,
    Altairus,
    Asaad
};

enum PinnacleCreatures
{
    Twister             = 47342,
    ErtansVortex        = 46007,
    HowlingGale         = 45572,
    SkyfallStar         = 52019,
    TempleAdept         = 45935,
    UnstableField       = 46492,
    CompletedField      = 47000
};

enum PinnacleSpells
{
    CallCyclones        = 86329,
    StormsEdge          = 86310,
    Gale                = 85084,
    Wind                = 88244,
    ChillingBreath      = 88308,
    StaticCling         = 87618,
    Supremacy           = 86930,
    GroundingField      = 87726,
    SlipstreamEnter     = 84965,
    SlipstreamTransit   = 85063,
    HandOfProtection    = 87772,
    GreaterHeal         = 87779,
    LightningLash       = 87762,
    Cloudburst          = 88170,
    Hurricane           = 88171,
    StormSurge          = 88055
};

Position const WindCenter = { -1216.12f, 64.026f, 734.26f };

struct Slipstream
{
    uint32 first;
    uint32 last;
    Position landing;
};

Slipstream const Routes[] =
{
    // Match the instance's slipstream slots, including both entrance shortcuts.
    { 3, 5, { -906.08f, -176.51f, 664.51f } },
    { 6, 10, { -1193.67f, 472.84f, 634.87f } },
    { 11, 11, { -337.63f, 15.31f, 626.98f } },
    { 12, 12, { -906.08f, -176.51f, 664.51f } },
    { 13, 13, { -1193.67f, 472.84f, 634.87f } }
};

Tactic FollowSlipstream(PlayerbotAI* ai, InstanceScript* instance)
{
    Player* bot = ai->GetBot();
    Player* leader = ai->GetMaster();
    if (!leader)
        leader = ai->GetGroupLeader();

    if (!leader || leader == bot || !leader->IsInMap(bot) || !bot->IsInPartyWith(leader) ||
        !leader->IsAlive() || ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return {};

    for (Slipstream const& route : Routes)
    {
        Creature* start = instance->GetCreature(route.first);
        if (!start || !start->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) ||
            !bot->IsWithinDistInMap(start, 60.0f) || std::abs(bot->GetPositionZ() - start->GetPositionZ()) > 12.0f)
            continue;

        // Do not leave a platform until the leader actually takes the ride.
        bool follow = leader->GetExactDist(route.landing) < 75.0f;
        if (Unit* vehicle = leader->GetVehicleBase())
            for (uint32 slot = route.first; slot <= route.last; ++slot)
                if (vehicle->GetGUID() == instance->GetGuidData(slot))
                    follow = true;

        if (!follow)
            continue;

        // Boarding is asynchronous. Do not cast Enter a second time while
        // the vehicle is assigning a seat to this party member.
        if (Casting(bot) == SlipstreamEnter || start->HasAura(SlipstreamEnter, bot->GetGUID()))
            return Tactic::Hold();

        if (bot->GetNPCIfCanInteractWith(start->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
            return Tactic::SpellClick(start);

        return PositionAt(bot, *start);
    }

    return {};
}

Position RadialPosition(Creature* boss, float angle, float distance, float floor)
{
    return { boss->GetPositionX() + distance * std::cos(angle), boss->GetPositionY() + distance * std::sin(angle), floor };
}

Tactic Cyclones(Player* bot, Creature* boss)
{
    float distance = bot->GetExactDist2d(boss);
    // React during the three-second recall. A proximity query alone includes
    // both combat reaches and even finds the outer ring at 25 yards.
    bool pulledIn = boss->HasAura(CallCyclones) || boss->HasAura(StormsEdge);
    if (!pulledIn)
        if (Creature* vortex = boss->FindNearestCreature(ErtansVortex, 12.0f))
            pulledIn = boss->GetExactDist2d(vortex) < 12.0f;

    if (distance > 17.0f || (pulledIn && distance < 11.0f))
        return TakeCover(bot, RadialPosition(boss, boss->GetAngle(bot), 14.0f, boss->GetPositionZ()));

    if (pulledIn)
        return Tactic::Hold();

    if (distance > 7.0f && (IsTank(bot) || (!IsHealer(bot) && !PlayerbotAI::IsRanged(bot))))
        return PositionAt(bot, RadialPosition(boss, boss->GetAngle(bot), 3.0f, boss->GetPositionZ()));

    return {};
}

Tactic FaceWind(Player* bot, Creature* boss)
{
    if (bot->GetMap()->IsHeroic())
    {
        std::vector<Hazard> hazards;
        AddHazards(bot, hazards, Twister, 5.0f);
        if (Tactic dodge = Avoid(bot, hazards, &WindCenter, 31.0f, 3.0f); dodge.response == Response::Move)
            return dodge;
    }

    // A healer or ranged attacker can take threat during a wind change.
    // Moving upwind at casting range would lead the dragon off the platform.
    bool targeted = boss->GetVictim() == bot;
    bool stayClose = targeted || IsTank(bot);
    if (Casting(boss) == ChillingBreath)
    {
        // Step out of the aimed 120 degree cone, even on the upwind side.
        if (!boss->HasInArc(2.0f * float(M_PI) / 3.0f, bot))
            return Tactic::Hold();

        float side = std::sin(boss->GetRelativeAngle(bot)) >= 0.0f ? 1.0f : -1.0f;
        return TakeCover(bot, RadialPosition(boss, boss->GetOrientation() + side * 1.4f, stayClose ? 3.0f : 7.0f, WindCenter.GetPositionZ()));
    }

    // Lead the dragon back across the middle before choosing a wind side.
    if (targeted && boss->GetExactDist2d(WindCenter) > 5.0f)
    {
        float angle = boss->GetAngle(WindCenter);
        return PositionAt(bot, { WindCenter.GetPositionX() + 4.0f * std::cos(angle),
                                 WindCenter.GetPositionY() + 4.0f * std::sin(angle), WindCenter.GetPositionZ() });
    }

    Creature* current = bot->GetMap()->GetCreature(boss->AI()->GetGUID(1));
    if (!current || !current->HasAura(Wind))
        return {};

    // Keep a stable spread for Chilling Breath across changes in wind.
    float angle = WindCenter.GetAngle(current);
    if (!stayClose)
    {
        uint8 slot = 0;
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            if (member.guid == bot->GetGUID())
                break;
            ++slot;
        }
        angle += (float(slot % 5) - 2.0f) * 0.48f;
    }

    // Altairus hovers ten yards above the floor. A tank standing at the
    // outer edge of melee reach would pull him round with each wind shift.
    // Give healers a short crossing so they can resume casting promptly.
    float distance = PlayerbotAI::IsRanged(bot) ? 17.0f : 9.0f;
    if (stayClose)
        distance = 3.0f;
    else if (IsHealer(bot))
        distance = 6.0f;
    Position position = RadialPosition(boss, angle, distance, WindCenter.GetPositionZ());
    if (position.GetExactDist2d(WindCenter) > 32.0f)
        position = RadialPosition(boss, angle, 6.0f, WindCenter.GetPositionZ());

    return PositionAt(bot, position, stayClose ? 0.9f : 2.0f);
}

Tactic Shelter(Player* bot, Creature* boss)
{
    if (bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    if (Spell* spell = boss->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (spell->GetSpellInfo()->Id == StaticCling && spell->GetRemainingCastTime() <= 550)
            return JumpInPlace(bot);

    // Read the same three corners the server tests for storm damage. The
    // protective aura itself starts after the first damaging tick.
    if (boss->HasAura(Supremacy) || boss->FindNearestCreature(UnstableField, 90.0f) ||
        boss->FindNearestCreature(CompletedField, 90.0f))
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        for (uint32 corner = 0; corner < 3; ++corner)
        {
            Creature* target = bot->GetMap()->GetCreature(boss->AI()->GetGUID(corner));
            if (!target)
                return {};

            x += target->GetPositionX();
            y += target->GetPositionY();
            z += target->GetPositionZ();
        }

        return TakeCover(bot, { x / 3.0f, y / 3.0f, z / 3.0f });
    }

    // Leave distant stars to ranged DPS. Chasing one to the rim can
    // put a melee player too far from the next grounding field.
    if (IsHealer(bot))
        return {};
    if (!IsTank(bot))
        if (Creature* star = FindEnemy(bot, SkyfallStar, PlayerbotAI::IsRanged(bot) ? 45.0f : 10.0f))
            return Tactic::Focus(star);

    return bot->IsValidAttackTarget(boss) ? Tactic::Focus(boss) : Tactic{};
}

Position const FirstRamp = { -1032.0f, 484.0f, 700.0f };
Position const SecondRamp = { -854.0f, 486.0f, 700.0f };


// Damage suppresses a gale for ten seconds. The same proc cooldown
// starts for a leader's hit and a bot's hit, so let either open the way.
Tactic CalmGale(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (bot->IsMounted() || IsHealer(bot) || ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return {};

    Player* leader = ai->GetMaster();
    if (!leader)
        leader = ai->GetGroupLeader();
    if (!leader || !leader->IsAlive() || !bot->IsInPartyWith(leader) || !bot->IsInMap(leader))
        return {};

    Creature* gale = nullptr;
    std::vector<Creature*> winds;
    bot->GetCreatureListWithEntryInGrid(winds, HowlingGale, 35.0f);
    for (Creature* wind : winds)
        if (leader->IsWithinDistInMap(wind, 32.0f) && bot->IsValidAttackTarget(wind))
            if (Aura* gust = wind->GetAura(Gale))
                if (!gust->IsProcOnCooldown(std::chrono::steady_clock::now()) &&
                    (!gale || bot->GetExactDist(wind) < bot->GetExactDist(gale)))
                    gale = wind;

    if (!gale)
        return {};

    // Let a shot in flight arrive before another bot spends its cooldown.
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (PlayerbotAI* other = GET_PLAYERBOT_AI(ally))
            {
                LastSpellCast const& last = other->GetAiObjectContext()->GetValue<LastSpellCast&>("last spell cast")->Get();
                if (last.target == gale->GetGUID() && last.timer + 2 > time(nullptr))
                    return {};
            }

    // Heroic Throw, Arcane Shot, Ice Lance, Earth Shock, Icy Touch, Throw,
    // Fel Flame, Moonfire, Judgement, Frostbolt, Shadow Bolt and Smite.
    return CastAvailable(ai, gale, { 57755, 3044, 30455, 8042, 45477, 2764, 77799, 8921, 20271, 116, 686, 585 });
}

// The two anti-magic pyramids protect packs on the way to Asaad. Pull
// back towards the cleared ramp, away from the next group.
Tactic LeavePyramid(Player* bot, Creature* enemy)
{
    Unit* target = enemy->GetVictim();
    Player* tank = target ? target->ToPlayer() : nullptr;
    if (!tank || !tank->GetSession()->IsBot() || !IsTank(tank) || (tank != bot && !bot->IsInPartyWith(tank)))
        return {};

    Position const& out = enemy->GetExactDist(FirstRamp) < enemy->GetExactDist(SecondRamp) ? FirstRamp : SecondRamp;
    if (bot->GetExactDist(out) > 49.0f || std::abs(bot->GetPositionZ() - out.GetPositionZ()) > 10.0f)
        return {};

    return PositionAt(bot, out, tank == bot ? 2.0f : 4.0f);
}

Tactic PinnaclePacks(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    std::vector<Creature*> pack;
    bot->GetCreatureListWithEntryInGrid(pack, 0, 48.0f);
    std::vector<Hazard> hazards;
    Creature* adept = nullptr;
    Creature* protectedEnemy = nullptr;
    Creature* warded = nullptr;
    Creature* caster = nullptr;
    bool wait = false;
    for (Creature* enemy : pack)
    {
        if (!enemy->IsAlive() || !enemy->IsInCombat())
            continue;

        if (DynamicObject* hurricane = enemy->GetDynObject(sSpellMgr->GetSpellIdForDifficulty(Hurricane, enemy)))
            hazards.push_back({ hurricane->GetPosition(), 9.5f });

        if (enemy->HasAura(StormSurge))
        {
            hazards.push_back({ enemy->GetPosition(), 9.5f });
            if (enemy == bot->GetVictim())
                wait = true;
        }

        if (!bot->IsValidAttackTarget(enemy) || !bot->IsWithinLOSInMap(enemy))
            continue;

        if (enemy->HasAura(GroundingField))
        {
            if (!protectedEnemy || enemy->GetVictim() == bot)
                protectedEnemy = enemy;
        }
        else if (enemy->GetEntry() == TempleAdept && (!adept || enemy->GetHealthPct() < adept->GetHealthPct()))
            adept = enemy;

        if (enemy->HasAura(HandOfProtection))
            warded = enemy;

        uint32 spell = Casting(enemy);
        if (spell == GreaterHeal)
        {
            if (Tactic heal = Interrupt(ai, enemy); heal.response != Response::None)
                return heal;
        }
        else if (spell == LightningLash || spell == Cloudburst)
            caster = enemy;
    }

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    if (caster)
        if (Tactic stop = Interrupt(ai, caster); stop.response != Response::None)
            return stop;

    if (protectedEnemy)
        if (Tactic pull = LeavePyramid(bot, protectedEnemy); pull.response != Response::None)
            return pull;

    if (warded)
        if (Tactic purge = DispelBossAura(ai, warded, { HandOfProtection }, hazards); purge.response != Response::None)
            return purge;

    // Stay on the cleared side once the aura fades. Following the leader
    // straight back through the pyramid would shield the same pack again.
    if (IsTank(bot))
        if (Unit* victim = bot->GetVictim())
            if (bot->IsWithinMeleeRange(victim) &&
                (bot->GetExactDist(FirstRamp) < 10.0f || bot->GetExactDist(SecondRamp) < 10.0f))
                return Tactic::Hold();

    if (adept && !IsTank(bot) && !IsHealer(bot))
        return Tactic::Focus(adept);

    return wait ? Tactic::Hold() : Tactic{};
}
}

Tactic VortexPinnacle(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (instance->GetBossState(Ertan) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Ertan))
            return Cyclones(bot, boss);

    if (instance->GetBossState(Altairus) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Altairus))
            return FaceWind(bot, boss);

    if (instance->GetBossState(Asaad) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Asaad))
            return Shelter(bot, boss);

    if (bot->HasAura(SlipstreamTransit))
        return Tactic::Hold();

    if (!bot->IsInCombat())
    {
        if (instance->GetBossState(Ertan) == DONE && instance->GetBossState(Altairus) != DONE)
            if (Tactic quiet = CalmGale(ai); quiet.response != Response::None)
                return quiet;

        return FollowSlipstream(ai, instance);
    }

    return PinnaclePacks(ai);
}
}
