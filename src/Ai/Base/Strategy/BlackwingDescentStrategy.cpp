/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "Creature.h"
#include "GenericSpellActions.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Pet.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellHistory.h"
#include "Vehicle.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>
#include <limits>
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

namespace Omnotron
{
// Instance keys from blackwing_descent.h. Look up the current summons
// on every decision. A wipe replaces all four and reshuffles the order.
enum Data : uint32 { Controller = 1, Electron = 17, Magmatron, Toxitron, Arcanotron };
enum Creatures : uint32 { Generator = 42733, Bomb = 42897, Puddle = 42920, Cloud = 42934 };
enum Spells : uint32
{
    Activated        = 78740,
    UnstableShield   = 79900,
    Lightning        = 79888,
    Barrier          = 79582,
    Incineration     = 79023,
    Acquiring        = 79501,
    Flamethrower     = 79505,
    PoisonShell      = 79835,
    Protocol         = 80053,
    Soaked           = 80011,
    Annihilator      = 79710,
    Conversion       = 79729,
    ConvertedPower   = 79735
};

uint32 Shield(Unit* unit)
{
    if (unit)
        switch (unit->GetEntry())
        {
            case 42179: return UnstableShield;
            case 42178: return Barrier;
            case 42180: return PoisonShell;
            case 42166: return Conversion;
        }
    return 0;
}

bool Online(Creature* golem)
{
    return golem && golem->IsAlive() && !golem->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE) &&
        EncounterAura(golem, Activated);
}

int32 Uptime(Unit* golem)
{
    if (Aura* active = EncounterAura(golem, Activated))
        return active->GetMaxDuration() - active->GetDuration();
    return 0;
}

bool Protected(Unit* target)
{
    uint32 const shield = Shield(target);
    if (!shield)
        return false;
    if (!Online(target->ToCreature()) || Casting(target) == shield || EncounterAura(target, shield))
        return true;

    // Leave time for projectiles already in flight. Toxitron casts his
    // shell ten seconds before the others. Channels can delay the cast.
    int32 const until = (shield == PoisonShell ? 40000 : 50000) - Uptime(target);
    return until <= 2000 && until >= -6000;
}

bool ShieldUp(InstanceScript* raid)
{
    for (Data key : { Electron, Magmatron, Toxitron, Arcanotron })
        if (Creature* golem = raid->GetCreature(key); Online(golem) && Protected(golem))
            return true;
    return false;
}

bool Participating(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Group* group = bot->GetGroup();
    return group && group->isRaidGroup() && group->GetLfgRoles(bot->GetGUID()) && !ai->HasStrategy("stay", ai->GetState());
}

struct Pair
{
    Creature* older = nullptr;
    Creature* newer = nullptr;

    explicit Pair(InstanceScript* raid)
    {
        for (Data key : { Electron, Magmatron, Toxitron, Arcanotron })
            if (Creature* golem = raid->GetCreature(key); Online(golem))
            {
                older = newer;
                newer = golem;
                if (older && Uptime(older) < Uptime(newer))
                    std::swap(older, newer);
            }
    }

    // A tank keeps the golem already on them across activation and
    // shutdown. A second tank picks up the newcomer, even if it picked
    // the same victim. Do not taunt a golem off a human tank.
    Creature* Assignment(Player* bot) const
    {
        Player* first = nullptr;
        Player* second = nullptr;
        for (Group::MemberSlot const& slot : bot->GetGroup()->GetMemberSlots())
            if (slot.roles & lfg::PLAYER_ROLE_TANK)
                if (Player* tank = bot->GetMap()->GetPlayer(slot.guid); tank && tank->IsAlive() &&
                    tank->GetExactDist2d(newer) < 70.0f)
                {
                    if (!first || (slot.flags & MEMBER_FLAG_MAINTANK))
                    {
                        second = first;
                        first = tank;
                    }
                    else if (!second)
                        second = tank;
                }

        if (bot != first && bot != second)
            return nullptr;
        if (!second)
            return newer;
        if (!older)
            return (newer->GetVictim() == second ? second : first) == bot ? newer : nullptr;

        Unit* holding = older->GetVictim();
        if (holding != first && holding != second)
            holding = newer->GetVictim() == first ? second : first;
        return bot == holding ? older : newer;
    }

    Creature* DamageTarget(bool melee) const
    {
        for (Creature* golem : { newer, older })
            if (golem && !Protected(golem) && !(melee && Shield(golem) == PoisonShell &&
                (EncounterAura(golem, Protocol) || (Uptime(golem) >= 13000 && Uptime(golem) < 26000))))
                return golem;
        return nullptr;
    }
};

constexpr float CenterX = -325.0f;
Position const Stack = { CenterX, -369.0f, 214.0f };

Position Offset(Position const& from, float radius, float angle)
{
    return { from.GetPositionX() + radius * std::cos(angle), from.GetPositionY() + radius * std::sin(angle), 214.0f };
}

bool InRoom(Position const& spot)
{
    float const y = spot.GetPositionY();
    return y >= -402.0f && y <= -356.0f && std::abs(spot.GetPositionX() - CenterX) <= 26.0f;
}

struct Room
{
    std::vector<Hazard> hazards;
    std::vector<Creature*> generators;
    std::vector<Creature*> clouds;
    Creature* bomb = nullptr;
    std::vector<Creature*> bombs;
    Creature* fire = nullptr;
    Player* marked = nullptr;
    float fireAngle = 0.0f;
    Creature* pursuer = nullptr;

    Room(Player* bot, Creature* magmatron)
    {
        // The golems can be moved. Read the actual summons, including
        // generators and puddles that outlive the golem's active time.
        std::vector<Creature*> nearby;
        bot->GetCreatureListWithEntryInGrid(nearby, 0, 75.0f);
        for (Creature* unit : nearby)
        {
            if (!unit->IsAlive())
                continue;
            switch (unit->GetEntry())
            {
                case Cloud:
                    clouds.push_back(unit);
                    hazards.push_back({ unit->GetPosition(), 13.5f });
                    break;
                case Puddle:
                    hazards.push_back({ unit->GetPosition(), 7.5f });
                    break;
                case Generator:
                    generators.push_back(unit);
                    break;
                case Bomb:
                    if (unit->GetVictim() == bot && bot->GetExactDist2d(unit) < 15.0f &&
                        (!pursuer || bot->GetExactDist2d(unit) < bot->GetExactDist2d(pursuer)))
                        pursuer = unit;
                    hazards.push_back({ unit->GetPosition(), unit->GetVictim() == bot ? 15.0f : 9.0f });
                    if (bot->IsValidAttackTarget(unit))
                    {
                        bombs.push_back(unit);
                        if (!bomb || bot->GetExactDist2d(unit) < bot->GetExactDist2d(bomb))
                            bomb = unit;
                    }
                    break;
            }
        }

        bool const charged = EncounterAura(bot, Lightning);
        for (Group::MemberSlot const& slot : bot->GetGroup()->GetMemberSlots())
            if (Player* ally = bot->GetMap()->GetPlayer(slot.guid); ally && ally->IsAlive())
            {
                // Let the marked player leave before scattering the whole
                // stack. Move the others if somebody cannot get clear.
                if (Aura* aura = EncounterAura(ally, Lightning); ally != bot && (charged || (aura && aura->GetDuration() < 8500)))
                    hazards.push_back({ ally->GetPosition(), 10.0f });
                if (Online(magmatron) && (EncounterAura(ally, Acquiring) || EncounterAura(ally, Flamethrower)))
                {
                    fire = magmatron;
                    marked = ally;
                    fireAngle = fire->GetAngle(ally);
                    // During the warning, anticipate where the runner
                    // will finish. Once the channel begins it tracks them.
                    float x, y, z;
                    if (ally->GetSession()->IsBot() && EncounterAura(ally, Acquiring) &&
                        ally->GetMotionMaster()->GetDestination(x, y, z))
                        fireAngle = fire->GetAngle(x, y);
                }
            }
    }

    bool InFire(Position const& spot) const
    {
        if (!fire)
            return false;
        // Cone spells also hit units inside the caster's boundary.
        return fire->GetExactDist2d(spot) < 3.0f || std::cos(fire->GetAngle(spot) - fireAngle) > 0.9f;
    }

    bool Safe(Position const& spot) const
    {
        if (!InRoom(spot) || InFire(spot))
            return false;
        for (Hazard const& hazard : hazards)
            if (spot.GetExactDist2d(hazard.center) < hazard.radius)
                return false;
        return true;
    }

    // Pick a position near the role's usual spot, preferring a short
    // escape from overlapping clouds, bombs and the Flamethrower cone.
    Tactic Move(Player* bot, Position const& desired, bool urgent = false) const
    {
        bool const danger = !Safe(*bot);
        if (fire && !danger && !urgent)
        {
            // The channel follows its target here. Hold a safe angle
            // instead of crossing the beam to get back to a generator.
            auto crosses = [&](Position const& dest)
            {
                return InFire(dest) || std::sin(fire->GetAngle(bot) - fireAngle) * std::sin(fire->GetAngle(dest) - fireAngle) < 0;
            };
            float x, y, z;
            if (bot->GetMotionMaster()->GetDestination(x, y, z) && crosses({ x, y, z }))
                return { Response::Stop, {}, {} };
            if (crosses(desired))
                return {};
        }
        if (!danger && Safe(desired) && ClearApproach(*bot, desired, hazards))
            return urgent ? TakeCover(bot, desired) : PositionAt(bot, desired);

        Position best;
        float score = std::numeric_limits<float>::max();
        auto consider = [&](Position const& point)
        {
            if (!Safe(point))
                return;
            float cost = point.GetExactDist2d(desired) + (danger ? 1.1f : 0.25f) * bot->GetExactDist2d(point);
            if (!danger && !ClearApproach(*bot, point, hazards))
                return;
            if (cost < score)
            {
                score = cost;
                best = point;
            }
        };
        if (InFire(*bot))
        {
            for (float sign : { -1.0f, 1.0f })
                consider(Offset(*fire, std::max(5.0f, bot->GetExactDist2d(fire)), fireAngle + sign * 0.6f));
            if (score < std::numeric_limits<float>::max())
                return TakeCover(bot, best, 0.5f);
        }
        consider(desired);
        consider(*bot);
        // Use fixed destinations around the hazard. Sampling around the
        // moving bot can reverse its course every tick inside a cloud.
        for (Hazard const& hazard : hazards)
            if (bot->GetExactDist2d(hazard.center) < hazard.radius + 2.0f ||
                desired.GetExactDist2d(hazard.center) < hazard.radius + 2.0f)
                for (uint32 i = 0; i < 16; ++i)
                    consider(Offset(hazard.center, hazard.radius + 1.5f, float(M_PI) * i / 8));
        for (float radius : { 6.0f, 12.0f, 18.0f, 24.0f })
            for (uint32 i = 0; i < 16; ++i)
                consider(Offset(desired, radius, float(M_PI) * i / 8));

        if (score == std::numeric_limits<float>::max())
            return {};
        return danger || urgent ? TakeCover(bot, best, 0.5f) : PositionAt(bot, best);
    }

    Position TankSpot(Player* bot, Creature* golem) const
    {
        float const side = bot->GetGroup()->GetMemberFlags(bot->GetGUID()) & MEMBER_FLAG_MAINTANK ? -1.0f : 1.0f;
        // Set Toxitron apart before Poison Protocol. Split off a shield
        // just before it forms so the other golem can still be attacked.
        if (Protected(golem) || (Shield(golem) == PoisonShell && Uptime(golem) < 27000))
            return { CenterX + side * 19.0f, -398.0f, 214.0f };

        Position const home = { CenterX + side * 3.0f, -398.0f, 214.0f };
        for (Creature* cloud : clouds)
            if (cloud->GetExactDist2d(golem) < 13.0f)
            {
                // Stand outside the cloud with the golem just inside it.
                Position edge = Offset(*cloud, 16.5f, cloud->GetAngle(home));
                if (Safe(edge) && edge.GetExactDist2d(home) < 12.0f)
                    return edge;
            }
        return home;
    }

    Position DamageSpot(Player* bot, Creature* target, bool melee) const
    {
        if (target)
        {
            for (Creature* field : generators)
            {
                float dist = target->GetExactDist2d(field);
                if (dist > (melee ? bot->GetMeleeRange(target) + 3.0f : 30.0f) || (!melee && dist < 10.0f))
                    continue;
                Position point = Offset(*field, melee ? 3.0f : 0.0f, field->GetAngle(target));
                if ((!melee || target->GetExactDist2d(point) >= 3.5f) && Safe(point) && ClearApproach(*bot, point, hazards))
                    return point;
            }
            if (melee)
                return Offset(*target, bot->GetMeleeRange(target) - 1.8f, target->GetAngle(Stack));
        }
        return Stack;
    }
};

Tactic Trap(PlayerbotAI* ai, Creature* toxitron)
{
    Player* bot = ai->GetBot();
    if (bot->getClass() != CLASS_HUNTER || !bot->HasSpell(13809) || bot->GetSpellHistory()->HasCooldown(13809) ||
        !Online(toxitron) || !EncounterAura(toxitron, Protocol) || !bot->IsWithinDistInMap(toxitron, 40.0f))
        return {};

    // Trap Launcher replaces Ice Trap with a ground-targeted spell.
    // Aim just in front of the spawn instead of running into the bombs.
    if (bot->HasAura(77769))
    {
        Position point = Offset(*toxitron, 3.0f, toxitron->GetAngle(Stack));
        if (ai->CanCastSpell(82941, point.GetPositionX(), point.GetPositionY(), point.GetPositionZ(), false))
            return { Response::Cast, point, {}, 82941 };
        return {};
    }
    if (!bot->GetSpellHistory()->HasCooldown(82941))
        return CastAvailable(ai, bot, { 77769 });
    return {};
}

Tactic KillBomb(PlayerbotAI* ai, Room const& room, Pair const& pair)
{
    Player* bot = ai->GetBot();
    Creature* bomb = room.bomb;
    if (bot->GetVictim() != bomb)
        return Tactic::Focus(bomb);

    if (!bomb->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED))
        if (Tactic slow = CastAvailable(ai, bomb, { 5116, 8056 }); slow.response == Response::Cast)
            return slow;

    if (!Protected(pair.older) && !Protected(pair.newer) &&
        std::any_of(room.bombs.begin(), room.bombs.end(), [bomb](Creature* other)
            { return other != bomb && other->GetExactDist2d(bomb) < 8.0f; }))
    {
        if (Tactic cleave = CastAvailable(ai, bomb, { 2643, 48045, 421 }); cleave.response == Response::Cast)
            return cleave;
        if (Tactic area = CastAvailable(ai, bomb, { 10, 5740, 16914, 61882 }); area.response == Response::Cast)
            return { Response::Cast, bomb->GetPosition(), {}, area.spellId };
    }
    if (!bomb->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED))
        if (Tactic slow = CastAvailable(ai, bomb, { 116 }); slow.response == Response::Cast)
            return slow;
    return Tactic::Focus(bomb);
}

Tactic Heal(PlayerbotAI* ai, Creature* magmatron)
{
    Player* bot = ai->GetBot();
    Player* patient = nullptr;
    Player* poisoned = nullptr;
    for (Group::MemberSlot const& slot : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(slot.guid); ally && ally->IsAlive() && bot->IsWithinDistInMap(ally, 39.0f))
        {
            if (EncounterAura(ally, Soaked))
                poisoned = ally;
            if (ally->HealthBelowPct(90) && (!patient || ally->GetHealthPct() < patient->GetHealthPct()))
                patient = ally;
        }

    if (poisoned && (!patient || patient->HealthAbovePct(50)))
        if (Tactic cleanse = CastAvailable(ai, poisoned, { 4987, 2782 }); cleanse.response == Response::Cast)
            return cleanse;

    if (patient)
    {
        bool heavy = (magmatron && EncounterAura(magmatron, Incineration)) || EncounterAura(patient, Flamethrower) ||
            EncounterAura(patient, Lightning) || patient->HealthBelowPct(55);
        if (Tactic heal = HealFocusedTarget(ai, patient, heavy); heal.response == Response::Cast)
            return heal;
    }
    return Tactic::Hold();
}
}

bool CheckOmnotronTargets(PlayerbotAI* ai)
{
    using namespace Omnotron;
    Player* bot = ai->GetBot();
    InstanceScript* raid = bot->GetInstanceScript();
    if (!raid || !bot->IsAlive() || bot->GetMap()->IsHeroic() || raid->GetBossState(Controller) != IN_PROGRESS || !Participating(ai))
        return false;

    bool stopped = false;
    for (CurrentSpellTypes type : { CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL, CURRENT_AUTOREPEAT_SPELL })
        if (Spell* spell = bot->GetCurrentSpell(type); spell && (Protected(spell->m_targets.GetUnitTarget()) ||
            (!spell->GetSpellInfo()->IsPositive() && spell->GetSpellInfo()->IsTargetingArea() && ShieldUp(raid))))
        {
            bot->InterruptSpell(type);
            stopped = true;
        }
    if (Protected(bot->GetVictim()))
    {
        bot->AttackStop();
        bot->SetSelection(ObjectGuid::Empty);
        stopped = true;
    }
    if (Pet* pet = bot->GetPet(); pet && Protected(pet->GetVictim()))
    {
        ai->PetFollow();
        stopped = true;
    }
    auto* target = ai->GetAiObjectContext()->GetValue<Unit*>("current target");
    if (Protected(target->Get()))
    {
        target->Set(nullptr);
        stopped = true;
    }
    return stopped;
}

bool BlockOmnotronAttack(Player* bot, Action* action)
{
    using namespace Omnotron;
    if (auto* cast = dynamic_cast<CastSpellAction*>(action))
        if (Protected(cast->GetTarget()))
            return true;

    std::string const name = action->getName();
    if (action->getThreatType() != Action::ActionThreatType::Aoe && name != "cleave" && name != "chain lightning" &&
        name != "multi-shot" && name != "blade flurry" && name != "sweeping strikes" && name != "flame orb" &&
        name != "frostfire orb")
        return false;

    return ShieldUp(bot->GetInstanceScript());
}

Tactic HandleOmnotron(PlayerbotAI* ai)
{
    using namespace Omnotron;
    Player* bot = ai->GetBot();
    InstanceScript* raid = bot->GetInstanceScript();
    if (!raid || !Participating(ai) || bot->GetExactDist2d(Stack) > 75.0f)
        return {};

    Pair pair(raid);
    if (!pair.newer)
        return Tactic::Hold();

    bool const healer = IsHealer(bot);
    bool const tank = IsTank(bot);
    bool const melee = !healer && (tank || !PlayerbotAI::IsRanged(bot, true));
    Creature* assigned = tank ? pair.Assignment(bot) : nullptr;
    Creature* magmatron = raid->GetCreature(Magmatron);
    Creature* arcanotron = raid->GetCreature(Arcanotron);
    Room room(bot, magmatron);
    bool const beam = room.marked == bot;
    bool const isolate = beam || EncounterAura(bot, Lightning);
    if (beam)
        room.fire = nullptr;

    // Tank on the far side of the field. A golem stops chasing as
    // soon as it is in melee reach, several yards short of its tank.
    if (assigned)
        for (Creature* field : room.generators)
            room.hazards.push_back({ field->GetPosition(), 5.5f + assigned->GetMeleeRange(bot) });

    Creature* target = assigned ? assigned : pair.DamageTarget(melee);
    if (assigned && Protected(assigned))
        target = nullptr;
    if (room.bomb && !healer && !melee)
        target = room.bomb;

    Position point = Stack;
    if (isolate)
    {
        // Leave room for the tanks to move along the back of the room.
        // Hold the beam on a flank through the full channel.
        float side = bot->GetPositionX() < CenterX ? -1.0f : 1.0f;
        point = { CenterX + 23.0f * side, beam ? -382.0f : -376.0f, 214.0f };
    }
    else if (assigned)
        point = room.TankSpot(bot, assigned);
    else if (room.fire || (target && target == room.bomb && bot->GetExactDist2d(target) < 29.0f))
        point = bot->GetPosition();
    else if (target && target != room.bomb)
        point = room.DamageSpot(bot, target, melee);

    if (room.pursuer)
        point = Offset(*room.pursuer, 21.0f, room.pursuer->GetAngle(bot));

    bool const urgent = isolate || !room.Safe(*bot) || (assigned && Protected(assigned)) ||
        (melee && !assigned && !target);
    Tactic move = room.Move(bot, point, urgent);
    if (move.response == Response::Stop || (urgent && move.response == Response::Move))
        return move;

    // Each action checks the current cast and its own cooldown again
    // when it runs. Once one kick lands the others save theirs.
    if (Online(arcanotron) && Casting(arcanotron) == Annihilator)
        if (Tactic kick = Interrupt(ai, arcanotron); kick.response == Response::Cast)
        {
            kick.interruptCast = true;
            return kick;
        }

    if (assigned && target && assigned->GetVictim() != bot)
        if (Tactic taunt = CastAvailable(ai, assigned, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;

    if (tank && bot->HealthBelowPct(55))
        if (Tactic save = TankCooldown(ai, true); save.response == Response::Cast)
            return save;

    if (healer)
        if (Tactic heal = Heal(ai, magmatron); heal.response == Response::Cast)
            return heal;

    if (Tactic trap = Trap(ai, raid->GetCreature(Toxitron)); trap.response == Response::Cast)
        return trap;

    if (move.response == Response::Move)
        return move;

    if (target && target == room.bomb)
        return KillBomb(ai, room, pair);

    if (Online(arcanotron) && !Protected(arcanotron) && EncounterAura(arcanotron, ConvertedPower))
        if (Tactic purge = DispelBossAura(ai, arcanotron, { ConvertedPower }, room.hazards); purge.response != Response::None)
            return purge;

    if (target && !Protected(target))
    {
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;
        if (!healer)
        {
            if (Tactic burst = BurstDamage(ai, target); burst.response == Response::Cast)
                return burst;
            return Tactic::Focus(target);
        }
    }
    return Tactic::Hold();
}
}
