/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "GenericSpellActions.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "SpellHistory.h"
#include "TemporarySummon.h"
#include <algorithm>
#include <cmath>
#include <vector>

namespace CataclysmDungeons
{
namespace
{
constexpr uint32 DataMaloriak = 4;

enum Creatures : uint32
{
    Aberration   = 41440,
    PrimeSubject = 41841,
    FlashFreeze  = 41576,
    MagmaJet     = 50030,
    JetFire      = 41901,
    AbsoluteZero = 41961
};

enum Spells : uint32
{
    FireImbued      = 78896,
    FrostImbued     = 78895,
    SlimeImbued     = 92917,
    UnstableMix     = 95663,
    ArcaneStorm     = 77896,
    Release         = 77569,
    ReleaseAll      = 77991,
    Remedy          = 77912,
    Drowned         = 77564,
    Flames          = 77786,
    BitingChill     = 77760,
    Frozen          = 77699,
    Slime           = 77615,
    AcidNova        = 78225,
    JetEruption     = 78095,
    JetPeriodic     = 93018,
    Berserk         = 26662
};

// The boss faces the entrance for the breath. Keep the kite lane
// beyond Growth Catalyst range until the cauldron knocks him back.
Position const MainSpot = { -106.0f, -456.0f, 73.5f };
Position const RaidSpot = { -106.0f, -442.0f, 73.3f };
Position const Stairs   = { -110.0f, -427.0f, 73.0f };
Position const LaneWest = { -127.0f, -424.0f, 73.0f };
Position const LaneEast = { -85.0f, -424.0f, 73.0f };

Position Offset(Position const& center, float angle, float distance)
{
    return { center.GetPositionX() + distance * std::cos(angle), center.GetPositionY() + distance * std::sin(angle), 73.5f };
}

struct Assignments
{
    Player* main = nullptr;
    Player* off = nullptr;
    uint32 slot = 0;
    bool melee = false;

    explicit Assignments(Player* bot)
    {
        // Use stable roster order. A freeze or a death should not move
        // everyone to a different blue position.
        uint32 close = 0, far = 0;
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(member.guid);
            if (!player || player->GetExactDist2d(MainSpot) > 80.0f)
                continue;

            if (member.roles & lfg::PLAYER_ROLE_TANK)
            {
                if (!player->IsAlive())
                    continue;
                if (!main || (member.flags & MEMBER_FLAG_MAINTANK))
                {
                    off = main;
                    main = player;
                }
                else if (!off)
                    off = player;
                continue;
            }

            bool const near = (member.roles & lfg::PLAYER_ROLE_DAMAGE) && !PlayerbotAI::IsRanged(player, true);
            uint32 index = near ? ++close : far++;
            if (player == bot)
            {
                melee = near;
                slot = index;
            }
        }
    }
};

struct Experiments
{
    std::vector<Creature*> active;
    uint32 released = 0;
    Creature* ice = nullptr;
    Player* frozen = nullptr;
    std::vector<Hazard> hazards;

    Experiments(Player* bot, Creature* boss)
    {
        std::vector<Creature*> nearby;
        boss->GetCreatureListWithEntryInGrid(nearby, 0, 110.0f);
        for (Creature* unit : nearby)
        {
            if (!unit->IsAlive())
                continue;
            switch (unit->GetEntry())
            {
                case Aberration:
                case PrimeSubject:
                    if (unit->HasAura(Drowned))
                        break;
                    // Count a released wave even during the jump. Wait
                    // until it lands before spending attacks or taunts.
                    if (unit->GetEntry() == Aberration)
                        ++released;
                    if (!unit->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_IMMUNE_TO_PC) && bot->IsValidAttackTarget(unit))
                        active.push_back(unit);
                    break;
                case FlashFreeze:
                    if (TempSummon* block = unit->ToTempSummon())
                        if (Unit* owner = block->GetSummoner(); owner && owner->IsPlayer() && EncounterAura(owner, Frozen))
                        {
                            frozen = owner->ToPlayer();
                            if (bot->IsValidAttackTarget(unit) && !unit->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE))
                                ice = unit;
                            if (owner != bot)
                                hazards.push_back({ unit->GetPosition(), 5.25f });
                        }
                    break;
                case AbsoluteZero:
                    hazards.push_back({ unit->GetPosition(), 6.5f });
                    break;
                case JetFire:
                    if (EncounterAura(unit, JetEruption))
                        hazards.push_back({ unit->GetPosition(), 4.5f });
                    break;
                case MagmaJet:
                    // Get out of the line as soon as the emitter appears.
                    if (unit->HasAura(JetPeriodic))
                        for (int i = 1; i <= 10; ++i)
                            hazards.push_back({ Offset(*unit, unit->GetOrientation(), i * 3.0f), 4.5f });
                    break;
                default:
                    break;
            }
        }
    }

    bool Safe(Position const& point) const
    {
        return std::none_of(hazards.begin(), hazards.end(), [&](Hazard const& hazard)
            { return point.GetExactDist2d(hazard.center) < hazard.radius; });
    }
};

// Keep a gap of more than five yards for Flash Freeze and Shatter.
// Seven melee spots plus the tank fit around Maloriak's combat reach.
// Outer ranks face the cauldron from the entrance side of the room.
Position Spread(Creature* boss, Assignments const& roles)
{
    if (roles.melee && roles.slot <= 7)
    {
        float front = roles.main ? boss->GetAngle(roles.main) : float(M_PI) / 2.0f;
        return Offset(*boss, front + roles.slot * float(M_PI) / 4.0f, 7.45f);
    }
    // An eighth melee can stand inside the ring, behind the boss.
    if (roles.melee && roles.slot == 8)
        return Offset(*boss, boss->GetAngle(RaidSpot) + float(M_PI), 1.0f);

    uint32 index = roles.melee ? 25 - roles.slot : roles.slot;
    return { -127.0f + float(index % 7) * 7.0f, -449.0f + float(index / 7) * 7.0f, 73.5f };
}

Tactic Kite(PlayerbotAI* ai, Creature* boss, Experiments const& adds, bool gather)
{
    Player* bot = ai->GetBot();
    Creature* loose = nullptr;
    Creature* closest = nullptr;
    uint32 nearby = 0;
    for (Creature* add : adds.active)
    {
        float dist = bot->GetExactDist2d(add);
        if (dist < 9.0f)
            ++nearby;
        if (!closest || dist < bot->GetExactDist2d(closest))
            closest = add;
        if (add->GetVictim() != bot && (!loose ||
            (add->GetEntry() == PrimeSubject && loose->GetEntry() == Aberration) ||
            (add->GetEntry() == loose->GetEntry() && dist < bot->GetExactDist2d(loose))))
            loose = add;
    }

    if (bot->HealthBelowPct(55))
        if (Tactic save = TankCooldown(ai, true); save.response == Response::Cast)
            return save;

    if (loose && loose->GetEntry() == Aberration)
        if (Tactic taunt = CastAvailable(ai, loose, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;

    // Build threat on the Prime Subjects with damage, not taunts.
    if (loose && !bot->IsWithinMeleeRange(loose))
        if (Tactic pull = CastAvailable(ai, loose, { 57755, 16857, 31935, 20271, 45477, 47541 }); pull.response == Response::Cast)
            return pull;

    if (nearby >= 2)
        if (Tactic cleave = CastAvailable(ai, bot, { 6343, 77758, 779, 48721, 26573, 2812 }); cleave.response == Response::Cast)
            return cleave;

    if (gather)
    {
        if (Tactic move = TakeCover(bot, Stairs); move.response == Response::Move)
            return move;
        return Tactic::Focus(closest ? closest : boss);
    }

    if (loose)
    {
        if (bot->IsWithinMeleeRange(loose))
            return Tactic::Focus(loose);
        Position approach = Offset(*loose, loose->GetAngle(Stairs), 3.0f);
        if (adds.Safe(approach))
            if (Tactic move = TakeCover(bot, approach); move.response == Response::Move)
                return move;
    }
    if (!closest)
    {
        if (Tactic move = PositionAt(bot, Stairs); move.response == Response::Move)
            return move;
        return Tactic::Hold();
    }

    // A fresh attack turns the tank back towards the pack and can
    // cancel the point movement. Finish each leg before reversing.
    if (bot->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
    {
        Position const& end = bot->GetExactDist2d(LaneWest) < bot->GetExactDist2d(LaneEast) ? LaneEast : LaneWest;
        if (adds.Safe(end) && ClearApproach(*bot, end, adds.hazards))
            if (Tactic run = TakeCover(bot, end); run.response == Response::Move)
                return run;
    }
    return Tactic::Hold();
}

Tactic SupportKite(PlayerbotAI* ai, Player* off)
{
    Player* bot = ai->GetBot();
    if (bot->getClass() != CLASS_HUNTER || !bot->HasSpell(13809) || bot->GetSpellHistory()->HasCooldown(13809) ||
        bot->GetSpellHistory()->HasCooldown(82941) || !bot->IsWithinDistInMap(off, 38.0f))
        return {};

    if (!bot->HasAura(77769))
        return CastAvailable(ai, bot, { 77769 }); // Trap Launcher

    Position point = off->GetPosition();
    if (ai->CanCastSpell(82941, point.GetPositionX(), point.GetPositionY(), point.GetPositionZ(), false))
        return { Response::Cast, point, {}, 82941 }; // Launched Ice Trap
    return {};
}

Tactic Heal(PlayerbotAI* ai, Experiments const& adds, bool heavy)
{
    Player* bot = ai->GetBot();
    Player* patient = nullptr;
    uint32 injured = 0;
    bool recovering = false;
    for (Group::MemberSlot const& slot : bot->GetGroup()->GetMemberSlots())
    {
        Player* ally = bot->GetMap()->GetPlayer(slot.guid);
        if (!ally || !ally->IsAlive() || !bot->IsWithinDistInMap(ally, 39.0f))
            continue;

        uint32 cast = Casting(ally);
        if (cast == 740 || cast == 64843)
            recovering = true;
        if (ally->HealthBelowPct(65))
            ++injured;
        if (ally->HealthBelowPct(90) && (!patient || ally->GetHealthPct() < patient->GetHealthPct()))
            patient = ally;
    }

    // Stagger Tranquility and Divine Hymn after the breath or during
    // Acid Nova. Keep emergency single-target heals available.
    if (heavy && !recovering && injured >= 3 && patient && patient->HealthAbovePct(35))
        if (Tactic channel = CastAvailable(ai, bot, { 740, 64843 }); channel.response == Response::Cast)
            return channel;

    if (adds.frozen && adds.frozen->HealthBelowPct(80) && (!patient || patient->HealthAbovePct(35)) &&
        bot->IsWithinDistInMap(adds.frozen, 39.0f))
        patient = adds.frozen;

    if (patient)
        return HealFocusedTarget(ai, patient, heavy || patient == adds.frozen || EncounterAura(patient, Flames) ||
            EncounterAura(patient, BitingChill) || EncounterAura(patient, AcidNova));
    return {};
}

Tactic BurnAdds(PlayerbotAI* ai, Experiments const& adds, bool melee)
{
    Player* bot = ai->GetBot();
    Creature* target = nullptr;
    for (Creature* add : adds.active)
        if (add->GetEntry() == Aberration && (!target || add->GetExactDist2d(Stairs) < target->GetExactDist2d(Stairs)))
            target = add;
    if (!target)
        return {};

    if (melee && !bot->IsWithinMeleeRange(target))
        if (Tactic close = TakeCover(bot, target->GetPosition(), 2.5f); close.response == Response::Move)
            return close;
    if (bot->GetVictim() != target)
        return Tactic::Focus(target);

    if (adds.active.size() > 1)
    {
        if (melee)
        {
            if (Tactic sweep = CastAvailable(ai, bot, { 51723, 1680, 53385, 48721, 779, 62078 }); sweep.response == Response::Cast)
                return sweep;
        }
        else
        {
            if (Tactic cleave = CastAvailable(ai, target, { 2643, 48045, 421 }); cleave.response == Response::Cast)
                return cleave;
            if (Tactic area = CastAvailable(ai, target, { 10, 5740, 16914, 61882 }); area.response == Response::Cast)
                return { Response::Cast, target->GetPosition(), {}, area.spellId };
        }
    }
    return Tactic::Focus(target);
}

Position FinalSpot(Player* bot, Creature* boss, Assignments const& roles, Experiments const& adds)
{
    if (roles.main == bot)
    {
        // Don't outrange taunt when the transition knocks Maloriak
        // back to the stairs or a damage dealer overtakes the tank.
        if (!boss->HasReactState(REACT_PASSIVE) && boss->GetVictim() != bot && bot->GetExactDist2d(boss) > 25.0f)
        {
            Position approach = Offset(*boss, boss->GetAngle(MainSpot), 12.0f);
            if (adds.Safe(approach) && ClearApproach(*bot, approach, adds.hazards))
                return approach;
        }

        // Keep a safe wall position after sidestepping. Doubling back
        // through the boss would aim the next jet at the raid.
        if (bot->GetPositionY() < -465.0f && bot->GetExactDist2d(boss) >= 4.0f &&
            std::cos(boss->GetAngle(bot) - boss->GetAngle(RaidSpot)) < 0.1f)
            return bot->GetPosition();

        for (Position const& spot : { Position(-106, -471, 74), Position(-118, -470, 74), Position(-94, -470, 74),
                                     Position(-130, -465, 74), Position(-82, -465, 74) })
            // At the stairs the raid is still between the boss and
            // the wall. Lead him past it before checking his facing.
            if ((boss->GetPositionY() > MainSpot.GetPositionY() ||
                 std::cos(boss->GetAngle(spot) - boss->GetAngle(RaidSpot)) < 0.2f) &&
                ClearApproach(*bot, spot, adds.hazards))
                return spot;
        return bot->GetPosition();
    }

    // Keep ranged slots stable while the boss moves along the wall.
    // Close the gap only if the usual slot is beyond casting range.
    float back = roles.main ? roles.main->GetAngle(boss) : boss->GetAngle(RaidSpot);
    float reach = roles.melee ? 6.2f : 24.0f;
    if (!roles.melee)
    {
        Position point = Spread(boss, roles);
        if (boss->GetExactDist2d(point) > 28.0f)
        {
            if (bot->GetExactDist2d(boss) <= 28.0f && bot->GetExactDist2d(point) < 15.0f)
                return bot->GetPosition();
            point = Offset(*boss, boss->GetAngle(point), reach);
        }
        if (ClearApproach(*bot, point, adds.hazards))
            return point;
        if (bot->GetExactDist2d(boss) <= 28.0f)
            return bot->GetPosition();
        back = boss->GetAngle(RaidSpot);
    }

    // A jet can cut off one flank. Look for another clear route into
    // attack range without crossing the trail or walking into a sphere.
    float const preferred = back + (int(roles.slot % 7) - 3) * 0.47f;
    for (int i = 0; i < 12; ++i)
    {
        float angle = preferred + ((i + 1) / 2) * (i % 2 ? -1.0f : 1.0f) * float(M_PI) / 6.0f;
        if (std::cos(angle - back) < -0.45f)
            continue;
        Position point = Offset(*boss, angle, reach);
        if (point.GetPositionY() < -476.0f || point.GetPositionY() > -420.0f ||
            point.GetPositionX() < -137.0f || point.GetPositionX() > -75.0f)
            continue;
        if (ClearApproach(*bot, point, adds.hazards))
            return point;
    }
    return bot->GetPosition();
}
}

bool BlockMaloriakAction(Action* action)
{
    // Only the encounter decides which Release casts to allow. Class
    // interrupts otherwise fire independently and leave all 18 for 25%.
    if (auto* cast = dynamic_cast<CastSpellAction*>(action))
    {
        std::string const spell = cast->getSpell();
        return spell == "kick" || spell == "pummel" || spell == "shield bash" || spell == "mind freeze" ||
            spell == "skull bash" || spell == "wind shear" || spell == "counterspell" || spell == "rebuke" ||
            spell == "silencing shot" || spell == "spell lock" || spell == "strangulate" || spell == "silence";
    }
    return false;
}

Tactic HandleMaloriak(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* raid = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!raid || !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) ||
        ai->HasStrategy("stay", ai->GetState()))
        return {};

    Creature* boss = raid->GetCreature(DataMaloriak);
    if (!boss || !boss->IsAlive() || bot->GetExactDist2d(boss) > 90.0f)
        return {};
    if (EncounterAura(bot, Frozen) || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    Assignments roles(bot);
    Experiments adds(bot, boss);
    bool const healer = IsHealer(bot);
    bool const main = bot == roles.main;
    bool const off = bot == roles.off;
    uint32 const cast = Casting(boss);
    bool const final = boss->HealthBelowPct(25) || boss->HasAura(UnstableMix) || cast == ReleaseAll;
    bool const red = !final && boss->HasAura(FireImbued);
    bool const blue = !final && boss->HasAura(FrostImbued);
    bool const slime = !final && (boss->HasAura(Slime) || bot->HasAura(Slime));

    // Count actual waves, including any missed kicks. Do not release
    // another group while cleaning up the first nine in green.
    if (cast == ArcaneStorm || (cast == Release && (adds.released >= 9 || boss->HasAura(SlimeImbued) || !roles.off)))
        if (Tactic kick = Interrupt(ai, boss); kick.response == Response::Cast)
        {
            kick.interruptCast = true;
            return kick;
        }

    if (!adds.hazards.empty() && !adds.Safe(*bot))
        if (Tactic dodge = Avoid(bot, adds.hazards, &RaidSpot, 39.0f, 4.0f); dodge.response == Response::Move)
            return dodge;

    if (EncounterAura(boss, Remedy))
        if (Tactic dispel = DispelBossAura(ai, boss, { Remedy }, adds.hazards); dispel.response != Response::None)
            return dispel;

    if (off)
        return Kite(ai, boss, adds, slime);

    if (main && !boss->HasReactState(REACT_PASSIVE) && boss->GetVictim() != bot)
        if (Tactic taunt = CastAvailable(ai, boss, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;

    if (main && (bot->HealthBelowPct(55) || (red && EncounterAura(bot, Flames))))
        if (Tactic save = TankCooldown(ai, true); save.response == Response::Cast)
            return save;

    bool const flames = EncounterAura(bot, Flames);
    Position point = main ? MainSpot : RaidSpot;
    if (final)
        point = FinalSpot(bot, boss, roles, adds);
    else if (slime)
    {
        if (!main && !healer)
            if (Tactic burn = BurnAdds(ai, adds, roles.melee); burn.response != Response::None)
                return burn;
        point = main ? Position(-110, -434, 73) : roles.melee ? Stairs : RaidSpot;
    }
    else if (!main && red)
    {
        if (flames)
            point = Offset(*boss, bot->GetPositionX() < boss->GetPositionX() ? float(M_PI) : 0.0f, 12.0f);
        else
        {
            float angle = roles.main ? boss->GetAngle(roles.main) : boss->GetAngle(RaidSpot);
            point = Offset(*boss, angle, roles.melee ? 5.5f : 10.0f);
        }
    }
    else if (!main && blue)
        point = Spread(boss, roles);
    else if (!main && roles.melee && !boss->HasReactState(REACT_PASSIVE))
        point = Offset(*boss, boss->GetAngle(RaidSpot), 5.0f);

    if (!slime && !final && roles.off && adds.released)
        if (Tactic slow = SupportKite(ai, roles.off); slow.response == Response::Cast)
            return slow;

    if (adds.Safe(point))
    {
        Tactic move = red || blue || slime || final ? TakeCover(bot, point, blue ? 0.4f : 1.25f) : PositionAt(bot, point);
        if (move.response == Response::Move)
            return move;
    }

    if (healer)
        if (Tactic heal = Heal(ai, adds, final || red || slime); heal.response == Response::Cast)
            return heal;

    // Shatter from outside the splash after healers have stabilised
    // the prisoner. A ranged DPS can be the one trapped in a small raid.
    if (adds.ice && !main && adds.frozen->HealthAbovePct(55) && bot->GetExactDist2d(adds.ice) > 5.0f &&
        bot->IsWithinDistInMap(adds.ice, 38.0f))
    {
        if (!healer && !roles.melee)
        {
            if (bot->GetVictim() != adds.ice)
                return Tactic::Focus(adds.ice);
            if (Tactic hit = CastAvailable(ai, adds.ice, { 2136, 44425, 3044, 8092, 78674, 8042, 133, 585, 5176, 29722, 403 });
                hit.response == Response::Cast)
                return hit;
            return Tactic::Focus(adds.ice);
        }

        // Assist without chasing the block. Preserve healer mana and
        // leave the main target selected for the normal class rotation.
        if (blue && (roles.melee || bot->GetPowerPct(POWER_MANA) > 50.0f))
            if (Tactic help = CastAvailable(ai, adds.ice, { 57755, 45477, 47541, 20271, 2764, 14914, 585, 879, 5176, 403 });
                help.response == Response::Cast)
                return help;
    }

    // Don't push a full pack through Release All Minions if the next
    // slime can kill it. Resume after the vial even if a few survived.
    if (!main && !healer && !final && adds.released >= 9 && boss->HealthBelowPct(30) &&
        !slime && !boss->HasAura(SlimeImbued) && !boss->HasAura(Berserk))
        return { Response::PauseDamage, {}, {}, 0, true };

    if (boss->HasAura(UnstableMix))
    {
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;
        if (!healer)
            if (Tactic burst = BurstDamage(ai, boss); burst.response == Response::Cast)
                return burst;
    }
    return healer ? Tactic::Hold() : Tactic::Focus(boss);
}
}
