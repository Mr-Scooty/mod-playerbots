/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
// Instance slots in lost_city_of_the_tolvir.h. Lockmaw has a separate
// combat state from the joint Lockmaw and Augh completion flag.
enum LostCityData
{
    Husam         = 0,
    Barim         = 2,
    Siamat        = 3,
    Lockmaw       = 4,
    Augh          = 5,
    Phoenix       = 7,
    Harbinger     = 8,
    FirstServant  = 10,
    LastServant   = 12
};

enum LostCityCreatures
{
    DustFlail           = 43650,
    FrenziedCrocolisk   = 43658,
    HeavensFury         = 43801,
    SoulFragment        = 43934,
    CloudBurst          = 44541,
    MinionOfSiamat      = 44704,
    Shockwave           = 44712,
    TempestStorm        = 44713,
    LandMine            = 44796,
    MineTarget          = 44840,
    Firebreather        = 44898,
    Plaguebringer       = 44976,
    Theurgist           = 44980,
    Darkcaster          = 44982,
    Earthquake          = 45126,
    AughWhirlwind       = 45378,
    AughBlowDart        = 45379,
    WindTunnel          = 48092,
    Landing             = 48097,
    BlazeFire           = 48907
};

enum LostCitySpells
{
    VenomousRage        = 81706,
    Darkness            = 82139,
    Repentance          = 82320,
    FiftyLashings       = 82506,
    PlagueOfAges        = 82622,
    PlagueFirstLeap     = 82637,
    PlagueSecondLeap    = 82640,
    WailingWinds        = 83089,
    ArmedMine           = 83111,
    ShockwaveVisual     = 83127,
    DeflectingWinds     = 84589,
    SmokeBomb           = 84768,
    Whirlwind           = 84784,
    Countdown           = 85523,
    BossWhirlwind       = 91408,
    BlazeOfTheHeavens   = 95248
};

Position const Courtyard = { -10869.0f, -1369.0f, 15.4f };
Position const Platform = { -10948.60f, -1400.09f, 35.6f };

Tactic FollowWindTunnel(PlayerbotAI* ai, bool engaged)
{
    Player* bot = ai->GetBot();
    if (bot->GetExactDist2d(Platform) > 125.0f ||
        ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return {};

    Player* leader = ai->GetMaster();
    if (!leader)
        leader = ai->GetGroupLeader();
    if (!leader || leader == bot || !leader->IsInMap(bot) || !bot->IsInPartyWith(leader) || !leader->IsAlive())
        return {};

    Unit* ride = leader->GetVehicleBase();
    if ((!ride || (ride->GetEntry() != WindTunnel && ride->GetEntry() != Landing)) &&
        (leader->GetPositionZ() < 30.0f || leader->GetExactDist2d(Platform) > 54.0f))
        return {};

    // The landing pads project over the edge. A normal formation offset
    // from a stationary leader here can put a follower in the street.
    if (bot->GetPositionZ() > 26.0f)
    {
        if (!engaged && bot->GetExactDist2d(Platform) > 35.0f)
        {
            float angle = Platform.GetAngle(bot);
            Position inside{ Platform.GetPositionX() + 32.0f * std::cos(angle),
                             Platform.GetPositionY() + 32.0f * std::sin(angle), Platform.GetPositionZ() };
            return PositionAt(bot, inside);
        }

        if (!engaged && leader->GetExactDist2d(Platform) > 35.0f && bot->GetExactDist2d(leader) < 22.0f)
            return Tactic::Hold();

        return {};
    }

    Creature* tunnel = bot->FindNearestCreature(WindTunnel, 50.0f);
    if (!tunnel || !tunnel->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK))
        return {};

    if (bot->GetNPCIfCanInteractWith(tunnel->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
        return Tactic::SpellClick(tunnel);

    return PositionAt(bot, *tunnel);
}

Tactic GeneralHusam(Player* bot)
{
    std::vector<Hazard> hazards;
    // The target appears before the mine is armed. Once the countdown
    // starts even players outside its small trigger can be hit.
    AddHazards(bot, hazards, MineTarget, 4.0f);
    std::vector<Creature*> mines;
    bot->GetCreatureListWithEntryInGrid(mines, LandMine, 24.0f);
    for (Creature* mine : mines)
        if (EncounterAura(mine, Countdown) || mine->HasAura(ArmedMine))
            hazards.push_back({ mine->GetPosition(), EncounterAura(mine, Countdown) ? 9.0f : 4.0f });

    std::vector<Creature*> waves;
    bot->GetCreatureListWithEntryInGrid(waves, Shockwave, 23.0f);
    for (Creature* wave : waves)
        if (wave->HasAura(ShockwaveVisual))
            hazards.push_back({ wave->GetPosition(), 5.5f });

    // The raised bases of the pillars are in line of sight but have no
    // chase path. Dodge along the flat part of the courtyard and step
    // back onto it if Bad Intentions left us on one of the bases.
    if (bot->GetExactDist2d(Courtyard) <= 46.0f)
    {
        if (std::abs(bot->GetPositionZ() - Courtyard.GetPositionZ()) > 0.75f)
            hazards.push_back({ bot->GetPosition(), 1.0f });
        return Avoid(bot, hazards, &Courtyard, 31.0f, 0.6f);
    }

    return Avoid(bot, hazards);
}

Tactic LockmawAndAugh(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, DustFlail, 9.0f);
    if (Creature* augh = bot->FindNearestCreature(AughWhirlwind, 25.0f))
        if (augh->HasAura(Whirlwind))
            hazards.push_back({ augh->GetPosition(), 8.0f });

    if (Creature* augh = bot->FindNearestCreature(AughBlowDart, 22.0f))
        if (Casting(augh) == SmokeBomb)
            hazards.push_back({ augh->GetPosition(), 7.0f });

    // Kite Augh across the clearing instead of running up the banks.
    if (Tactic avoid = Avoid(bot, hazards, boss ? &boss->GetHomePosition() : nullptr, 22.0f); avoid.response != Response::None)
        return avoid;

    if (boss)
        if (Tactic dispel = DispelBossAura(ai, boss, { VenomousRage }, hazards); dispel.response != Response::None)
            return dispel;

    // The crocolisks fixate on a bleeding player. Leave the tank on
    // Lockmaw and keep damage dealers off the invulnerable Augh.
    if (IsHealer(bot))
        return {};

    if (!IsTank(bot))
        if (Creature* crocolisk = FindEnemy(bot, FrenziedCrocolisk, 40.0f))
            return Tactic::Focus(crocolisk);

    return boss && bot->IsValidAttackTarget(boss) ? Tactic::Focus(boss) : Tactic{};
}

Tactic CircleHallowedGround(Player* bot, Creature* boss, Creature* harbinger)
{
    float angle = boss->GetAngle(bot);
    float delta = std::remainder(boss->GetAngle(harbinger) - angle, 2.0f * float(M_PI));
    if (std::abs(delta) <= 0.7f)
        return {};

    // The courtyard wall can cut across the shorter arc, depending
    // on where Barim was tanked. Check ahead before picking a side.
    auto point = [boss](float a)
    {
        return Position{ boss->GetPositionX() + 17.0f * std::cos(a),
                         boss->GetPositionY() + 17.0f * std::sin(a), boss->GetPositionZ() };
    };

    float step = std::copysign(0.7f, delta);
    for (float offset = 0.4f; offset < std::abs(delta); offset += 0.4f)
    {
        Position check = point(angle + std::copysign(offset, delta));
        if (!boss->IsWithinLOS(check.GetPositionX(), check.GetPositionY(), check.GetPositionZ() + 1.0f))
        {
            step = -step;
            break;
        }
    }

    return PositionAt(bot, point(angle + step));
}

Tactic HighProphet(PlayerbotAI* ai, InstanceScript* instance, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, HeavensFury, 6.0f);
    if (bot->GetMap()->IsHeroic())
    {
        AddHazards(bot, hazards, BlazeFire, 4.5f);
        if (Creature* blaze = instance->GetCreature(Phoenix))
            if (blaze->HasAura(BlazeOfTheHeavens))
                hazards.push_back({ blaze->GetPosition(), 5.0f });
    }
    bool banished = bot->HasAura(Darkness);
    if (banished && boss->HasAura(Repentance))
        hazards.push_back({ boss->GetPosition(), 15.0f });

    if (Tactic avoid = Avoid(bot, hazards); avoid.response == Response::Move)
        return avoid;

    bool healer = IsHealer(bot);
    if (!banished)
    {
        Player* victim = boss->GetVictim() ? boss->GetVictim()->ToPlayer() : nullptr;
        if (healer && victim)
        {
            // Fifty Lashings can finish the tank while the healer
            // is spending three global cooldowns curing the party.
            if (boss->HasAura(FiftyLashings) && victim->HealthBelowPct(65))
                return HealFocusedTarget(ai, victim, true);

            // Use Shadowfiend before Repentance changes the targets.
            if (bot->getClass() == CLASS_PRIEST && bot->GetPower(POWER_MANA) < bot->GetMaxPower(POWER_MANA) * 0.8f &&
                (boss->HealthAbovePct(70) || boss->HealthBelowPct(50)))
                if (Tactic fiend = CastAvailable(ai, boss, { 34433 }); fiend.response != Response::None)
                    return fiend;
        }

        // Plague of Ages and both leaps are diseases. Cover them even if
        // the player with Cleanse is assigned to damage or tanking.
        if (bot->HasSpell(528) || bot->HasSpell(4987))
            for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
                if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
                    if (ally->IsAlive() && (EncounterAura(ally, PlagueOfAges) || EncounterAura(ally, PlagueFirstLeap) ||
                        EncounterAura(ally, PlagueSecondLeap)))
                        if (Tactic cure = CastAvailable(ai, ally, { 528, 4987 }); cure.response != Response::None)
                            return cure;

        if (IsTank(bot) && boss->GetVictim() == bot && boss->HasAura(FiftyLashings))
            if (Tactic defend = TankCooldown(ai, bot->HealthBelowPct(50)); defend.response != Response::None)
                return defend;

        // End the last set of lashings before the healer runs dry.
        if (!healer && !IsTank(bot) && boss->HealthBelowPct(50))
            if (Tactic burn = BurstDamage(ai, boss); burn.response != Response::None)
                return burn;

        return !healer && bot->IsValidAttackTarget(boss) ? Tactic::Focus(boss) : Tactic{};
    }

    Creature* harbinger = instance->GetCreature(Harbinger);
    if (!harbinger || !harbinger->IsAlive() || !bot->IsValidAttackTarget(harbinger))
        return Tactic::Hold();

    if (Tactic haste = PartyHaste(ai); haste.response != Response::None)
        return haste;

    bool tank = IsTank(bot);
    bool ranged = healer || PlayerbotAI::IsRanged(bot);
    if (tank && harbinger->GetVictim() && harbinger->GetVictim() != bot)
        if (Tactic taunt = CastAvailable(ai, harbinger, { 355, 6795, 56222, 62124 }); taunt.response != Response::None)
            return taunt;

    // Repentance throws the party to opposite sides of Hallowed Ground.
    if (!tank && harbinger->GetExactDist2d(boss) > 12.0f && bot->GetExactDist2d(harbinger) > (ranged ? 23.0f : 6.0f))
        if (Tactic route = CircleHallowedGround(bot, boss, harbinger); route.response == Response::Move)
            return route;

    if (healer)
        return {};

    // Ranged players handle distant fragments. Melee can intercept nearby
    // ones without leaving the phoenix to run back across the middle.
    if (!tank)
        if (Creature* soul = bot->FindNearestCreature(SoulFragment, ranged ? 35.0f : 8.0f))
            if (bot->IsValidAttackTarget(soul) && bot->IsWithinLOSInMap(soul) && soul->GetExactDist2d(boss) > 13.0f)
                return Tactic::Focus(soul);

    if (harbinger->GetExactDist2d(boss) < 13.0f && bot->GetVictim() == harbinger)
        return Tactic::Hold();

    return Tactic::Focus(harbinger);
}

Tactic LordOfTheSouthWind(PlayerbotAI* ai, InstanceScript* instance, Creature* boss)
{
    Player* bot = ai->GetBot();
    if (bot->GetPositionZ() < 30.0f)
        return {};

    // Stay inside the central disk. The outer lip is interrupted by gaps.
    if (bot->HasAura(WailingWinds) || bot->GetExactDist2d(Platform) > 35.0f)
        return PositionAt(bot, Platform, 5.0f);

    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, CloudBurst, 7.0f);
    AddHazards(bot, hazards, TempestStorm, 8.0f);
    Tactic avoid = Avoid(bot, hazards, &Platform, 32.0f);
    if (avoid.response == Response::Move)
        return avoid;

    // Minions cast Chain Lightning throughout both stages. Ranged damage
    // can finish one before it depletes without drawing the tank off a Servant.
    if (Creature* minion = FindEnemy(bot, MinionOfSiamat, 45.0f))
    {
        if (Tactic stop = Interrupt(ai, minion); stop.response != Response::None)
            return stop;
        if (!IsTank(bot) && !IsHealer(bot) && PlayerbotAI::IsRanged(bot) &&
            bot->GetDistance(minion) < 30.0f && minion->HealthAbovePct(15) && boss->HealthAbovePct(15))
            return Tactic::Focus(minion);
    }

    if (boss->HasAura(DeflectingWinds))
    {
        // If several Servants overlap, finish the oldest one first.
        for (uint32 slot = FirstServant; slot <= LastServant; ++slot)
            if (Creature* servant = instance->GetCreature(slot))
                if (servant->IsAlive() && bot->IsValidAttackTarget(servant) && bot->IsWithinLOSInMap(servant))
                {
                    // Move the last Servant off the rim before the shield
                    // breaks and Wailing Winds scatters the group.
                    if (slot == LastServant && servant->GetVictim() == bot && bot->GetExactDist2d(Platform) > 10.0f)
                        return PositionAt(bot, Platform, 6.0f);

                    if (Tactic stop = Interrupt(ai, servant); stop.response != Response::None)
                        return stop;
                    if (IsHealer(bot) || (avoid.response == Response::Hold && bot->GetVictim() == servant))
                        return avoid;

                    return Tactic::Focus(servant);
                }
    }

    if (avoid.response == Response::Hold || IsHealer(bot))
        return avoid;

    return bot->IsValidAttackTarget(boss) ? Tactic::Focus(boss) : Tactic{};
}

Tactic TolvirGuards(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, Earthquake, 10.0f);
    if (Tactic avoid = Avoid(bot, hazards); avoid.response != Response::None)
        return avoid;

    for (uint32 entry : { Firebreather, Darkcaster, Plaguebringer, Theurgist })
        if (Creature* caster = FindEnemy(bot, entry, 35.0f))
        {
            if (Tactic stop = Interrupt(ai, caster); stop.response != Response::None)
                return stop;
            if (!IsTank(bot) && !IsHealer(bot))
                return Tactic::Focus(caster);
        }

    return {};
}
}

Tactic LostCityOfTheTolvir(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (bot->GetVehicle() || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    if (instance->GetBossState(Husam) == IN_PROGRESS)
        return GeneralHusam(bot);

    if (instance->GetBossState(Lockmaw) == IN_PROGRESS)
        return LockmawAndAugh(ai, instance->GetCreature(Lockmaw));

    if (instance->GetBossState(Augh) == IN_PROGRESS)
        if (Creature* augh = instance->GetCreature(Augh))
        {
            if (augh->HasAura(BossWhirlwind))
                return Avoid(bot, { { augh->GetPosition(), 8.0f } });
            if (!IsHealer(bot) && bot->IsValidAttackTarget(augh))
                return Tactic::Focus(augh);
        }

    if (instance->GetBossState(Barim) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Barim))
            return HighProphet(ai, instance, boss);

    bool engaged = instance->GetBossState(Siamat) == IN_PROGRESS;
    if (Tactic ride = FollowWindTunnel(ai, engaged); ride.response != Response::None)
        return ride;

    if (engaged)
        if (Creature* boss = instance->GetCreature(Siamat))
            return LordOfTheSouthWind(ai, instance, boss);

    return bot->IsInCombat() ? TolvirGuards(ai) : Tactic{};
}
}
