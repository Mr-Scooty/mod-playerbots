/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "CreatureAI.h"
#include "FollowMovementGenerator.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "PathGenerator.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "SpellAuras.h"
#include "TemporarySummon.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace CataclysmDungeons
{
namespace
{
enum EncounterData : uint32
{
    Atramedes      = 3,
    InAir          = 0,
    LastShieldUser = 3
};

enum Creatures : uint32
{
    SonarPulse         = 41546,
    SonarBomb          = 49623,
    TrackingFlames     = 41879,
    ReverberatingFlame = 41962,
    GroundFire         = 41807,
    FlameTrail         = 42001
};

enum Spells : uint32
{
    Vertigo        = 77717,
    SearingFlame   = 77840,
    SonicTarget    = 78075,
    SonicBreath    = 78098,
    SonarTrigger   = 92519,
    ClashAir       = 78168,
    RoaringFlame   = 78023
};

Position const Arena = { 130.0f, -225.0f, 75.5f };
Position const TankSpot = { 108.5f, -225.0f, 75.5f };
constexpr float ArenaRadius = 51.0f;
constexpr float Pi = float(M_PI);

Position Offset(Position const& source, float angle, float range)
{
    return { source.GetPositionX() + range * std::cos(angle), source.GetPositionY() + range * std::sin(angle), 75.5f };
}

struct ArenaState
{
    Unit* breathTarget = nullptr;
    Creature* flame = nullptr;
    Unit* chased = nullptr;
    std::vector<Creature*> shields;
    std::vector<Hazard> hazards;

    explicit ArenaState(Creature* boss)
    {
        std::vector<Creature*> units;
        boss->GetCreatureListWithEntryInGrid(units, 0, 155.0f);
        for (Creature* unit : units)
        {
            if (!unit->IsAlive() || unit->GetExactDist2d(Arena) > 70.0f)
                continue;

            switch (unit->GetEntry())
            {
                // Ten shields share eight creature entries. Identify
                // each available gong by its live spell-click flags.
                case 41445: case 42947: case 42949: case 42951:
                case 42954: case 42956: case 42958: case 42960:
                    if (unit->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) &&
                        !unit->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE))
                        shields.push_back(unit);
                    break;
                case GroundFire:
                case FlameTrail:
                    hazards.push_back({ unit->GetPosition(), 5.0f });
                    break;
                case SonarBomb:
                    // The marker outlives the missile. Allow the raid
                    // back into the area after impact.
                    if (TempSummon* bomb = unit->ToTempSummon(); bomb && bomb->GetTimer() > 3100)
                        hazards.push_back({ unit->GetPosition(), 8.0f });
                    break;
                case SonarPulse:
                {
                    // Step out of the disc's path before it reaches us.
                    float angle = unit->GetOrientation();
                    float x, y, z;
                    if (unit->GetMotionMaster()->GetDestination(x, y, z))
                        angle = unit->GetAngle(x, y);
                    else if (TempSummon* pulse = unit->ToTempSummon())
                        if (Unit* target = pulse->GetSummoner())
                            angle = unit->GetAngle(target);

                    for (float lead : { 0.0f, 4.0f, 8.0f, 12.0f })
                        hazards.push_back({ Offset(*unit, angle, lead), 6.4f });
                    break;
                }
                case TrackingFlames:
                    if (TempSummon* tracking = unit->ToTempSummon())
                        breathTarget = tracking->GetSummoner();
                    break;
                case ReverberatingFlame:
                    flame = unit;
                    // Spell focus can hide UNIT_FIELD_TARGET. Follow the
                    // movement generator, including retargets after death.
                    if (auto* follow = dynamic_cast<FollowMovementGenerator*>(unit->GetMotionMaster()->topOrNull()))
                        chased = follow->GetTarget();
                    hazards.push_back({ unit->GetPosition(), 8.0f });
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

struct Assignment
{
    Player* tank = nullptr;
    Player* keeper = nullptr;
    Player* patient = nullptr;
    uint32 index = 0;
    uint32 rangedCount = 0;
    std::vector<Hazard> neighbours;
    uint32 ranged = 0;
    int32 highestSound = 0;
    bool melee = false;

    Assignment(Player* bot, bool air, Unit* chased, ObjectGuid previous)
    {
        // Stable slots survive deaths. A human can use a gong at any
        // time but is never assumed to have accepted the assignment.
        unsigned best = 100;
        uint32 order = 0;
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(member.guid);
            if (!player || !member.roles || player->GetExactDist2d(Arena) > 112.0f)
                continue;

            bool isTank = member.roles & lfg::PLAYER_ROLE_TANK;
            bool healer = member.roles & lfg::PLAYER_ROLE_HEALER;
            bool close = isTank || (!healer && !PlayerbotAI::IsRanged(player, true));
            if (player == bot)
            {
                index = order;
                melee = close;
                ranged = rangedCount;
            }
            ++order;
            if (!close)
                ++rangedCount;
            if (!player->IsAlive())
                continue;

            if (air && player != bot)
                neighbours.push_back({ player->GetPosition(), 7.0f });

            highestSound = std::max(highestSound, player->GetPower(POWER_ALTERNATE_POWER));
            if (player->HealthBelowPct(87) && bot->IsWithinDistInMap(player, 39.0f) &&
                (!patient || player->GetHealthPct() < patient->GetHealthPct()))
                patient = player;

            if (isTank && (!tank || (member.flags & MEMBER_FLAG_MAINTANK)))
                tank = player;

            if (isTank || !player->GetSession()->IsBot() || player->GetVehicle() || player == chased ||
                player->GetGUID() == previous || player->HasUnitState(UNIT_STATE_LOST_CONTROL))
                continue;
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(player); ai && ai->HasStrategy("stay", ai->GetState()))
                continue;

            unsigned rank = healer ? 4 : close ? 2 : 1;
            if (air && !healer && (player->HasSpell(2983) || player->HasSpell(68992) || player->HasAura(768)))
                rank = 0;
            if (rank < best)
            {
                best = rank;
                keeper = player;
            }
        }
    }
};

Creature* ChooseShield(Player* keeper, ArenaState const& room)
{
    Creature* best = nullptr;
    float lowest = std::numeric_limits<float>::max();
    for (Creature* shield : room.shields)
    {
        float distance = keeper->GetExactDist2d(shield);
        // A long flight to the shield buys time before the handoff.
        if (room.flame)
            distance += std::max(0.0f, 65.0f - room.flame->GetExactDist2d(shield)) * 0.8f;
        if (!room.Safe(shield->GetPosition()))
            distance += 25.0f;
        if (distance < lowest)
        {
            best = shield;
            lowest = distance;
        }
    }
    return best;
}

bool RedirectFlame(Creature* boss, ArenaState const& room, Assignment const& raid, ObjectGuid previous)
{
    Aura* sonar = EncounterAura(boss, SonarTrigger);
    if (!sonar || !room.flame || !room.chased || sonar->GetDuration() < 4000)
        return false;

    // The first few seconds of pursuit are slow. Wait until the
    // flame gains speed or threatens to overtake the runner.
    bool danger = room.flame->GetExactDist2d(room.chased) < 9.0f;
    if (!previous)
        return sonar->GetDuration() < 21000 || (danger && sonar->GetDuration() < 24500) || raid.highestSound >= 90;

    // A manual click also starts this cooldown. Save a shield for the
    // next Searing Flame even if we lose the first runner.
    if (Player* user = boss->GetMap()->GetPlayer(previous); user && user->HasAura(ClashAir))
        return false;
    return room.shields.size() > 1 && sonar->GetDuration() < 11000 && (danger || raid.highestSound >= 85);
}

Tactic ApproachShield(Player* bot, Creature* shield, ArenaState const& room, bool ring)
{
    if (bot->GetNPCIfCanInteractWith(shield->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
    {
        if (!ring)
            return {};
        Tactic click = Tactic::SpellClick(shield);
        click.interruptCast = true;
        return click;
    }

    // The shields have six yards of reach. Ring them from the
    // arena floor, clear of the raised bases along the wall.
    float angle = shield->GetAngle(Arena);
    for (float offset : { 0.0f, 0.45f, -0.45f, 0.75f, -0.75f })
    {
        Position point = Offset(*shield, angle + offset, 9.0f);
        if (point.GetExactDist2d(Arena) > ArenaRadius)
            continue;
        if (room.Safe(point) && (ring || ClearApproach(*bot, point, room.hazards)))
            if (Tactic move = TakeCover(bot, point, 0.6f); move.response == Response::Move)
                return move;
    }
    return {};
}

// A gong pedestal can block line of sight to every formation
// point. Let the navmesh find a way back onto the arena floor.
Tactic LeavePedestal(Player* bot, ArenaState const& room)
{
    if (bot->GetExactDist2d(Arena) <= ArenaRadius || bot->IsWithinLOS(Arena.GetPositionX(), Arena.GetPositionY(), Arena.GetPositionZ() + 1.0f))
        return {};

    float angle = Arena.GetAngle(bot);
    for (float step : { 0.0f, -0.25f, 0.25f, -0.5f, 0.5f })
    {
        Position point = Offset(Arena, angle + step, 44.0f);
        if (!room.Safe(point))
            continue;
        float x = point.GetPositionX(), y = point.GetPositionY();
        float z = bot->GetMapHeight(x, y, point.GetPositionZ() + 3.0f, true, 10.0f);
        if (!std::isfinite(z) || std::abs(z - point.GetPositionZ()) > 3.0f)
            continue;

        PathGenerator path(bot);
        if (path.CalculatePath(x, y, z) && path.GetPathType() == PATHFIND_NORMAL)
            return Tactic::Dodge({ x, y, z });
    }
    return {};
}

Tactic RunAlongEdge(PlayerbotAI* ai, ArenaState const& room)
{
    Player* bot = ai->GetBot();
    if (room.flame && bot->GetExactDist2d(room.flame) < 25.0f && !bot->HasAura(2983) &&
        !bot->HasAura(1850) && !bot->HasAura(68992))
    {
        if (bot->HasAura(768))
            if (Tactic dash = CastAvailable(ai, bot, { 1850 }); dash.response == Response::Cast)
                return dash;
        if (Tactic sprint = CastAvailable(ai, bot, { 2983, 68992 }); sprint.response == Response::Cast)
            return sprint;
    }

    float angle = Arena.GetAngle(bot);
    for (float turn : { -0.36f, -0.55f, -0.25f, 0.36f })
        for (float radius : { 49.0f, 44.0f, 38.0f })
        {
            Position point = Offset(Arena, angle + turn, radius);
            if (room.Safe(point))
                if (Tactic run = TakeCover(bot, point); run.response == Response::Move)
                    return run;
        }
    return Avoid(bot, room.hazards, &Arena, ArenaRadius, 4.0f);
}

Tactic MoveForBreath(Player* bot, Creature* boss, ArenaState const& room)
{
    // The tracking creature starts at its summoner, then follows it.
    // Lead the sweep clockwise and step clear on either side of it.
    bool targeted = room.breathTarget == bot;
    float angle = boss->GetAngle(bot);
    float delta = std::remainder(angle - boss->GetOrientation(), 2.0f * Pi);
    if (!targeted && (delta > 1.1f || delta < -1.55f))
        return Tactic::Hold();

    float direction = targeted || delta < 0.0f ? -1.0f : 1.0f;
    // Match the runner's turning radius ahead of the sweep. At
    // ranged distance the same run speed loses ground every tick.
    float radius = direction < 0.0f ? 15.0f : std::clamp(bot->GetExactDist2d(boss), 18.0f, 33.0f);
    for (float step : { 0.75f, 1.1f, 0.5f })
    {
        Position point = Offset(*boss, angle + direction * step, radius);
        if (point.GetExactDist2d(Arena) < ArenaRadius && room.Safe(point))
            if (Tactic run = TakeCover(bot, point); run.response == Response::Move)
                return run;
    }
    return Tactic::Hold();
}

// A short retreat directly away from a pulse lets the disc catch
// up again and pulls the dragon along with the tank. Sidestep on
// his melee ring instead, leaving the centre clear for landing.
Tactic MeleePosition(Player* bot, Creature* boss, Assignment const& raid, ArenaState const& room, bool dodge)
{
    bool tank = raid.tank == bot;
    float radius = bot->GetMeleeRange(boss) - 2.0f;
    float angle = boss->GetAngle(bot);
    if (!dodge)
    {
        if (tank && boss->GetExactDist2d(Arena) > 10.0f)
        {
            Position home = boss->GetPositionX() > 160.0f ? TankSpot : Offset(Arena, boss->GetAngle(Arena), radius);
            if (ClearApproach(*bot, home, room.hazards))
                return PositionAt(bot, home);
        }
        if (tank)
            angle = Pi;
        else if (raid.tank)
            angle = raid.tank->GetAngle(boss);
    }

    for (float step : { 0.0f, 0.52f, -0.52f, 0.94f, -0.94f, 1.36f, -1.36f, 1.8f, -1.8f, 2.4f, -2.4f, Pi })
    {
        if (dodge && step == 0.0f)
            continue;
        Position point = Offset(*boss, angle + step, radius);
        if (point.GetExactDist2d(Arena) > ArenaRadius)
            continue;
        if (dodge)
        {
            if (bot->GetExactDist2d(point) < 21.0f && room.Safe(point))
                if (Tactic move = TakeCover(bot, point); move.response == Response::Move)
                    return move;
        }
        else if (ClearApproach(*bot, point, room.hazards))
            return PositionAt(bot, point);
    }
    return {};
}

Tactic PositionForPhase(Player* bot, Creature* boss, Assignment const& raid, ArenaState const& room, bool air)
{
    if (!air && raid.melee)
        return MeleePosition(bot, boss, raid, room, false);

    // Stagger the two airborne ranks away from the outer kite path.
    float angle = air ? Pi + 2.0f * Pi * (float(raid.index) - 1.0f) / (bot->GetMap()->Is25ManRaid() ? 25.0f : 10.0f) :
        2.0f * Pi * raid.ranged / std::max(1u, raid.rangedCount);
    float radius = air ? (raid.index % 2 ? 31.0f : 40.0f) : 32.0f;
    for (float step : { 0.0f, 0.22f, -0.22f, 0.48f, -0.48f, 0.8f, -0.8f, 1.4f, -1.4f })
    {
        Position point = Offset(Arena, angle + step, radius);
        if (!ClearApproach(*bot, point, room.hazards))
            continue;
        return PositionAt(bot, point, 1.2f);
    }
    return {};
}
}

Tactic HandleAtramedes(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!instance || !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) ||
        ai->HasStrategy("stay", ai->GetState()) || bot->GetExactDist2d(Arena) > 112.0f)
        return {};

    Creature* boss = instance->GetCreature(Atramedes);
    if (!boss || !boss->IsAlive() || !boss->IsAIEnabled())
        return {};

    bool const air = boss->AI()->GetData(InAir);
    ObjectGuid previous = air ? boss->AI()->GetGUID(LastShieldUser) : ObjectGuid::Empty;
    ArenaState room(boss);
    uint32 const cast = Casting(boss);
    bool const breath = !air && (cast == SonicBreath || (room.breathTarget && cast == SonicTarget));
    Unit* runner = breath ? room.breathTarget : room.chased;
    Assignment raid(bot, air, runner, previous);
    bool const tank = bot == raid.tank;
    bool const healer = IsHealer(bot);
    bool const vertigo = EncounterAura(boss, Vertigo);
    Creature* shield = bot == raid.keeper ? ChooseShield(bot, room) : nullptr;
    // One Sonic Breath tick adds 20 Sound. Intervene before a
    // player can go straight from 80 to Devastation.
    bool const emergency = raid.highestSound >= (breath ? 80 : 90) && room.shields.size() > 3;
    bool ring = shield && (air ? RedirectFlame(boss, room, raid, previous) :
        !vertigo && (cast == SearingFlame || emergency));

    // Start running as soon as the gong is struck. Don't wait for
    // the flame to reach it and start following the new target.
    if (air && room.flame && (room.chased == bot || (!room.chased && previous == bot->GetGUID())))
        if (Tactic kite = RunAlongEdge(ai, room); kite.response != Response::None)
            return kite;

    if (ring)
        if (Tactic use = ApproachShield(bot, shield, room, true); use.response != Response::None)
            return use;

    if (Tactic exit = LeavePedestal(bot, room); exit.response == Response::Move)
        return exit;

    if (breath)
        if (Tactic run = MoveForBreath(bot, boss, room); run.response == Response::Move)
            return run;

    // During takeoff let the raid leave its ground formation. Once
    // bombs start, keep each escape route clear of other players too.
    if (air && room.flame && !shield)
        room.hazards.insert(room.hazards.end(), raid.neighbours.begin(), raid.neighbours.end());

    if (!air && !breath && raid.melee && !room.Safe(*bot))
        if (Tactic side = MeleePosition(bot, boss, raid, room, true); side.response == Response::Move)
            return side;

    if (!room.Safe(*bot))
        if (Tactic escape = Avoid(bot, room.hazards, &Arena, ArenaRadius, 4.0f); escape.response == Response::Move)
            return escape;

    if (tank && !air && !boss->HasReactState(REACT_PASSIVE) && !breath && !vertigo && boss->GetVictim() != bot)
        if (Tactic taunt = CastAvailable(ai, boss, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;

    if (tank && bot->HealthBelowPct(60))
        if (Tactic save = TankCooldown(ai, true); save.response == Response::Cast)
            return save;

    if (!breath)
    {
        if (shield)
        {
            if (Tactic ready = ApproachShield(bot, shield, room, false); ready.response == Response::Move)
                return ready;
        }
        else if (Tactic move = PositionForPhase(bot, boss, raid, room, air); move.response == Response::Move)
            return move;
    }

    // A priest with Body and Soul can help a runner save Sprint
    // for the faster airborne pursuit.
    if (bot->HasAura(64127) || bot->HasAura(64129))
    {
        if (runner && !runner->HasAura(6788) && !runner->HasAura(17))
            if (Tactic shieldRunner = CastAvailable(ai, runner, { 17 }); shieldRunner.response == Response::Cast)
                return shieldRunner;
    }

    if (healer && raid.patient)
        if (Tactic heal = HealFocusedTarget(ai, raid.patient, raid.patient->HealthBelowPct(60) ||
            EncounterAura(raid.patient, RoaringFlame) || raid.patient->GetPower(POWER_ALTERNATE_POWER) > 60);
            heal.response == Response::Cast)
            return heal;

    if (air)
        return healer ? Tactic::Hold() : Tactic{ Response::PauseDamage, {}, {} };

    if (vertigo)
    {
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;
        if (!healer)
            if (Tactic burn = BurstDamage(ai, boss); burn.response == Response::Cast)
                return burn;
    }

    return healer ? Tactic::Hold() : Tactic::Focus(boss);
}
}
