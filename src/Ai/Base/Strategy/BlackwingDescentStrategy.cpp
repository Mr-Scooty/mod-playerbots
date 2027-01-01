/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "SpellHistory.h"
#include "Vehicle.h"
#include "WorldSession.h"
#include <vector>

namespace CataclysmDungeons
{
namespace
{
enum MagmawCreatures : uint32
{
    PincerOne       = 41620,
    PincerTwo       = 41789,
    SpikeStalker    = 41767,
    PillarOfFlame   = 41843,
    LavaParasite    = 41806,
    VomitParasite   = 42321,
    ExposedHead     = 42347,
    RoomStalker     = 47196
};

enum MagmawSpells : uint32
{
    ImpaleSelf       = 77907,
    LaunchHookOne    = 77917,
    LaunchHookTwo    = 77941,
    Infection        = 78941,
    InfectiousVomit  = 78097,
    SwelteringArmor  = 78199,
    CrashWarning     = 87949,
    MassiveCrash     = 88253
};

// Viewed from the spike. The two inner positions are on solid ground,
// inside Magmaw's melee reach and on opposite sides of Massive Crash.
Position const MeleeLeft    = { -317.0f, -33.0f, 211.4f };
Position const TankRight    = { -298.0f, -46.0f, 212.0f };
Position const Healers      = { -316.0f, -39.0f, 211.7f };
Position const BaitLeft     = { -333.0f, -50.0f, 212.2f };
Position const BaitRight    = { -315.0f, -65.0f, 213.0f };
Position const Rally        = { -316.0f, -49.0f, 212.1f };
Position const RetreatLeft  = { -342.0f, -43.0f, 211.9f };
Position const RetreatRight = { -305.0f, -73.0f, 213.4f };
Position const Isolation    = { -329.0f, -62.0f, 212.8f };
Position const IsolateLeft  = { -331.0f, -35.0f, 211.6f };
Position const IsolateRight = { -299.0f, -59.0f, 212.6f };

bool Infected(Player* player)
{
    return EncounterAura(player, Infection) || EncounterAura(player, InfectiousVomit);
}

Player* ActiveTank(Player* bot, Creature* boss)
{
    Player* main = nullptr;
    Player* relief = nullptr;
    for (Group::MemberSlot const& slot : bot->GetGroup()->GetMemberSlots())
    {
        if (!(slot.roles & lfg::PLAYER_ROLE_TANK))
            continue;
        Player* tank = bot->GetMap()->GetPlayer(slot.guid);
        if (!tank || !tank->IsAlive() || tank->GetExactDist2d(boss) > 65.0f)
            continue;

        if (slot.flags & MEMBER_FLAG_MAINTANK)
            main = tank;
        else
            relief = tank;

        // Keep the new tank after the previous tank's armor recovers.
        if (boss->GetVictim() == tank && !EncounterAura(tank, SwelteringArmor))
            return tank;
    }
    if (main && (!relief || !EncounterAura(main, SwelteringArmor)))
        return main;
    return relief;
}

bool IsRider(Player* bot, Creature* boss)
{
    // Never reserve a seat for a human player. Count occupied pincers
    // first, then fill the remaining seats in stable raid order.
    uint8 seats = 0;
    for (int8 seat : { 0, 1 })
        if (Unit* pincer = boss->GetVehicleKit()->GetPassenger(seat))
            if (pincer->GetVehicleKit() && pincer->GetVehicleKit()->GetAvailableSeatCount())
                ++seats;
    if (!seats)
        return false;

    // Prefer melee, then ranged. The spare tank can fill a vacancy
    // while the other tank is in the jaws. Keep healers free to cast.
    enum Priority { Melee, Ranged, SpareTank };
    for (Priority priority : { Melee, Ranged, SpareTank })
        for (Group::MemberSlot const& slot : bot->GetGroup()->GetMemberSlots())
        {
            if (!(slot.roles & (lfg::PLAYER_ROLE_DAMAGE | lfg::PLAYER_ROLE_TANK)))
                continue;
            Player* member = bot->GetMap()->GetPlayer(slot.guid);
            if (!member || !member->GetSession()->IsBot() || !member->IsAlive() || member->GetVehicle() ||
                member->GetExactDist2d(boss) > 60.0f || member->HasUnitState(UNIT_STATE_LOST_CONTROL) ||
                Infected(member))
                continue;

            Priority role = slot.roles & lfg::PLAYER_ROLE_TANK ? SpareTank : PlayerbotAI::IsRanged(member, true) ? Ranged : Melee;
            if (role != priority)
                continue;
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(member); ai && ai->HasStrategy("stay", ai->GetState()))
                continue;
            if (member == bot)
                return true;
            if (!--seats)
                return false;
        }
    return false;
}

Tactic LaunchHook(Creature* boss, Creature* pincer)
{
    if (!boss->HasAura(MassiveCrash) || pincer->GetVehicleBase() != boss)
        return Tactic::Hold();

    bool const first = pincer->GetEntry() == PincerOne;
    uint32 const hook = first ? LaunchHookOne : LaunchHookTwo;
    uint32 const partnerHook = first ? LaunchHookTwo : LaunchHookOne;
    Unit* other = boss->GetVehicleKit()->GetPassenger(first ? 1 : 0);
    if (!other || !other->GetVehicleKit() || pincer->GetSpellHistory()->HasCooldown(hook))
        return Tactic::Hold();

    Unit* rider = other->GetVehicleKit()->GetPassenger(0);
    Creature* spike = boss->FindNearestCreature(SpikeStalker, 60.0f);
    if (!rider || !rider->IsPlayer() || !spike || spike->HasAura(hook))
        return Tactic::Hold();

    // Both bots fire as soon as both seats and spells are ready. If a
    // player boards, follow their shot while it is still on the spike.
    if (!spike->HasAura(partnerHook) && (!rider->ToPlayer()->GetSession()->IsBot() ||
        other->GetSpellHistory()->HasCooldown(partnerHook)))
        return Tactic::Hold();
    return { Response::VehicleCast, spike->GetPosition(), pincer->GetGUID(), hook };
}

Position const* SafeSide(Creature* boss)
{
    // Read the steam the room stalkers actually display. Asking the
    // instance for a crash target would start a second crash.
    if (!boss->HasReactState(REACT_PASSIVE))
        return nullptr;

    std::vector<Creature*> stalkers;
    boss->GetCreatureListWithEntryInGrid(stalkers, RoomStalker, 80.0f);
    int left = 0, right = 0;
    for (Creature* stalker : stalkers)
        if (stalker->HasAura(CrashWarning))
        {
            if (stalker->GetExactDist2d(BaitLeft) < stalker->GetExactDist2d(BaitRight))
                ++left;
            else
                ++right;
        }
    if (!left && !right)
        return nullptr;
    return left > right ? &TankRight : &MeleeLeft;
}

Position const& RangedStack(Player* bot, Creature* pillar)
{
    // A pillar on the edge of the stack still moves everyone to the
    // same side. Once it despawns, use one ranged bot as the reference
    // so that returning riders and late arrivals rejoin the group.
    if (pillar)
        return pillar->GetExactDist2d(BaitLeft) < pillar->GetExactDist2d(BaitRight) ? BaitRight : BaitLeft;

    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (member.roles & lfg::PLAYER_ROLE_DAMAGE)
            if (Player* anchor = bot->GetMap()->GetPlayer(member.guid); anchor && anchor->IsAlive() &&
                anchor->GetSession()->IsBot() && !anchor->GetVehicle() && !Infected(anchor) && PlayerbotAI::IsRanged(anchor, true))
                return anchor->GetExactDist2d(BaitLeft) < anchor->GetExactDist2d(BaitRight) ? BaitLeft : BaitRight;
    return BaitLeft;
}

Tactic ClearParasites(PlayerbotAI* ai, Creature* boss, Position const& stack)
{
    Player* bot = ai->GetBot();
    std::vector<Creature*> parasites;
    for (uint32 entry : { LavaParasite, VomitParasite })
        boss->GetCreatureListWithEntryInGrid(parasites, entry, 55.0f);

    Creature* nearest = nullptr;
    uint32 count = 0;
    for (Creature* add : parasites)
        if (add->IsAlive() && !add->GetVehicle() && bot->IsValidAttackTarget(add))
        {
            ++count;
            if (!nearest || bot->GetExactDist2d(add) < bot->GetExactDist2d(nearest))
                nearest = add;
        }
    if (!nearest)
        return {};

    // Give the stack room to cast. Retreat away from an approaching
    // wave instead of crossing the parasites on the way to the other bait.
    if (bot->GetExactDist2d(nearest) < 10.0f)
    {
        if (Tactic root = CastAvailable(ai, bot, { 122, 2484 }); root.response != Response::None)
            return root;
    }
    if (nearest->GetExactDist2d(stack) < 12.0f)
    {
        Position const& escape = stack.GetExactDist2d(BaitLeft) < 1.0f ? RetreatLeft : RetreatRight;
        if (Tactic dodge = TakeCover(bot, escape); dodge.response == Response::Move)
            return dodge;
    }
    else if (Tactic move = PositionAt(bot, stack, 2.0f); move.response == Response::Move)
        return move;

    if (bot->GetVictim() != nearest)
        return Tactic::Focus(nearest);

    if (count > 1)
    {
        // Blizzard, Rain of Fire, Hurricane and Earthquake need a ground
        // destination. Multi-Shot, Mind Sear and Chain Lightning use a unit.
        if (Tactic area = CastAvailable(ai, nearest, { 10, 5740, 16914, 61882 }); area.response == Response::Cast)
            return { Response::Cast, nearest->GetPosition(), {}, area.spellId };
        if (Tactic cleave = CastAvailable(ai, nearest, { 2643, 48045, 421 }); cleave.response == Response::Cast)
            return cleave;
    }
    if (!nearest->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED))
        if (Tactic slow = CastAvailable(ai, nearest, { 5116, 116, 8056 }); slow.response == Response::Cast)
            return slow;
    return Tactic::Focus(nearest);
}

Tactic HealRaid(PlayerbotAI* ai, Player* tank, bool mangle)
{
    Player* bot = ai->GetBot();
    Player* patient = nullptr;
    for (Group::MemberSlot const& slot : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(slot.guid); ally && ally->IsAlive() &&
            ally->HealthBelowPct(85) && bot->IsWithinDistInMap(ally, 39.0f) &&
            (!patient || ally->GetHealthPct() < patient->GetHealthPct()))
            patient = ally;

    // The tank is targetable in the jaws. Prioritize the next Mangle
    // tick and cover the armor reduction until the other tank takes over.
    if (tank && tank->IsAlive() && bot->IsWithinDistInMap(tank, 39.0f) &&
        tank->HealthBelowPct(mangle ? 92 : 65) && (!patient || patient->HealthAbovePct(40)))
        patient = tank;

    if (patient)
    {
        bool const heavy = mangle || EncounterAura(patient, SwelteringArmor) || Infected(patient);
        if (Tactic heal = HealFocusedTarget(ai, patient, heavy); heal.response != Response::None)
            return heal;
    }
    return Tactic::Hold();
}
}

Tactic HandleMagmaw(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Group* group = bot->GetGroup();
    InstanceScript* raid = bot->GetInstanceScript();
    if (!raid || !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) ||
        ai->HasStrategy("stay", ai->GetState()))
        return {};

    Creature* boss = raid->GetCreature(0);
    if (!boss || !boss->IsAlive() || !boss->GetVehicleKit() || bot->GetExactDist2d(boss) > 70.0f)
        return {};

    if (Creature* ride = bot->GetVehicleCreatureBase())
    {
        if (ride->GetEntry() == PincerOne || ride->GetEntry() == PincerTwo)
            return LaunchHook(boss, ride);

        if (ride == boss)
        {
            if (bot->HealthBelowPct(85))
                if (Tactic save = TankCooldown(ai, true); save.response == Response::Cast)
                    return save;
            if (ai->IsInVehicle(false, false, true) && bot->IsValidAttackTarget(boss))
                return Tactic::Focus(boss);
        }
        return Tactic::Hold();
    }
    if (bot->GetVehicle() || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    bool const healer = IsHealer(bot);
    bool const ranged = !healer && !IsTank(bot) && PlayerbotAI::IsRanged(bot, true);
    Unit* passenger = boss->GetVehicleKit()->GetPassenger(2);
    Player* tank = passenger ? passenger->ToPlayer() : ActiveTank(bot, boss);
    bool const mounting = boss->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK);
    bool const rider = passenger && !healer && IsRider(bot, boss);
    Position const* safe = SafeSide(boss);
    Creature* pillar = boss->FindNearestCreature(PillarOfFlame, 60.0f);

    // Stack both riders in click range before the six-second window.
    // The crash itself can still stun players just after mounting opens.
    if (rider && mounting && bot->IsWithinDistInMap(boss, INTERACTION_DISTANCE) &&
        (!safe || bot->GetExactDist2d(*safe) < 4.0f))
    {
        Tactic click = Tactic::SpellClick(boss);
        click.interruptCast = true;
        return click;
    }

    Position const* point = &MeleeLeft;
    bool urgent = false;
    if (bot != tank && Infected(bot))
    {
        // Keep Infectious Vomit away from the group even when a crash
        // forces everyone onto the same side of the room.
        point = !safe ? &Isolation : safe == &MeleeLeft ? &IsolateLeft : &IsolateRight;
        urgent = true;
    }
    else if (safe)
    {
        point = safe;
        urgent = true;
    }
    else if (passenger && ranged && !rider && !boss->HasReactState(REACT_PASSIVE))
    {
        // Mangle starts before the steam. Get within a short run of
        // either safe side even if we just kited a wave to the back.
        point = &Rally;
        urgent = true;
    }
    else if (bot == tank)
    {
        point = &TankRight;
        urgent = !bot->IsWithinMeleeRange(boss);
    }
    else if (healer)
        point = &Healers;
    else if (ranged && !rider)
        point = &RangedStack(bot, pillar);

    if (pillar && !safe)
    {
        // A raid with nobody beyond the preferred range can also get a
        // pillar in melee. Keep the tank in range on the opposite side.
        if (pillar->GetExactDist2d(*point) < 9.0f)
            point = pillar->GetExactDist2d(MeleeLeft) < pillar->GetExactDist2d(TankRight) ? &TankRight : &MeleeLeft;
        if (bot->GetExactDist2d(pillar) < 8.0f)
        {
            if (bot->getClass() == CLASS_HUNTER)
                if (Tactic trap = CastAvailable(ai, bot, { 13809 }); trap.response == Response::Cast)
                    return trap;
            urgent = true;
        }
    }

    if (ranged && !rider && !safe && !passenger && !urgent && !boss->HasAura(ImpaleSelf))
        if (Tactic adds = ClearParasites(ai, boss, *point); adds.response != Response::None)
            return adds;

    Tactic move = (urgent || rider) ? TakeCover(bot, *point, 2.0f) : PositionAt(bot, *point, 2.0f);
    if (move.response == Response::Move)
        return move;

    if (IsTank(bot) && (bot->HealthBelowPct(45) || (EncounterAura(bot, SwelteringArmor) && bot->HealthBelowPct(75))))
        if (Tactic save = TankCooldown(ai, true); save.response != Response::None)
            return save;

    if (!passenger && !boss->HasReactState(REACT_PASSIVE) && bot == tank && boss->GetVictim() != bot)
        if (Tactic taunt = CastAvailable(ai, boss, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;

    // The other head is an invisible damage-sharing proxy. Only attack
    // the real head once the encounter makes it selectable.
    if (boss->HasAura(ImpaleSelf))
        if (Creature* head = boss->FindNearestCreature(ExposedHead, 50.0f); head &&
            !head->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE) && bot->IsValidAttackTarget(head))
        {
            if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
                return haste;
            if (healer)
                return HealRaid(ai, tank, false);
            if (Tactic burn = BurstDamage(ai, head); burn.response == Response::Cast)
                return burn;
            return Tactic::Focus(head);
        }

    if (healer)
        return HealRaid(ai, tank, passenger != nullptr);

    return Tactic::Focus(boss);
}
}
