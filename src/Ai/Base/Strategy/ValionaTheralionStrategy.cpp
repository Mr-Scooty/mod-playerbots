/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "Creature.h"
#include "GameTime.h"
#include "GenericSpellActions.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MoveSpline.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "TemporarySummon.h"
#include "ThreatManager.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
enum Encounter : uint32
{
    DragonSiblings      = 1,
    Theralion           = 6,
    Valiona             = 7,
    TwilightRealm       = 290,
    Portal              = 46301,
    UnstableTwilight    = 46304,
    DestructionStalker  = 46374,
    FabulousFlames      = 46448,
    FlameTrigger        = 46147,
    Blackout            = 86788,
    DevouringFlames     = 86840,
    DazzlingDestruction = 86383,
    EngulfingMagic      = 86622,
    MeteoriteMark       = 88518,
    TwilightMeteorite   = 86013,
    TwilightFlames      = 86194
};

constexpr float Pi = float(M_PI);
Position const Center = { -740.8f, -683.6f, 831.9f };
constexpr float Lanes[] = { -725.0f, -741.0f, -758.0f };
constexpr char const* Warnings[] =
{
    "Deep Breath on the entrance side!",
    "Deep Breath down the middle!",
    "Deep Breath on the exit side!"
};

Position Offset(Position const& origin, float angle, float distance)
{
    return { origin.GetPositionX() + distance * std::cos(angle), origin.GetPositionY() + distance * std::sin(angle),
        Center.GetPositionZ() };
}

bool Shifted(Player* player)
{
    return player->GetPhaseShift().HasPhase(TwilightRealm);
}

bool Grounded(Creature* dragon)
{
    return dragon->IsAlive() && dragon->HasReactState(REACT_AGGRESSIVE) &&
        !dragon->HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY);
}

// The flight to a lane and the pass itself both end at about Z 850.
// Between passes Valiona climbs to Z 859 over the centre of the hall.
// Reading the spline endpoint gives advance warning even on a repeat.
int8 BreathLane(Creature* valiona)
{
    if (!valiona->HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY))
        return -1;
    auto dest = valiona->movespline->FinalDestination();
    if (dest.z < 849.0f || dest.z > 852.0f || std::abs(dest.y - Center.GetPositionY()) < 75.0f)
        return -1;
    for (int8 i = 0; i < 3; ++i)
        if (std::abs(dest.x - Lanes[i]) < 3.0f)
            return i;
    return -1;
}

struct Raid
{
    Player* tank = nullptr;
    Player* caller = nullptr;
    Player* blackout = nullptr;
    Player* meteor = nullptr;
    std::vector<Player*> players;
    std::vector<Player*> engulfed;
    unsigned slot = 0;
    unsigned count = 0;
    int32 untilMeteor = 0;
    bool ranged = false;
    bool protectedRaid = false;

    Raid(Player* bot, Creature* valiona, TwilightPull& pull)
    {
        auto now = GameTime::GetGameTimeSteadyPoint();
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(member.guid);
            if (!player || !player->IsAlive() || player->IsBeingTeleported() || Shifted(player) ||
                Center.GetExactDist2d(player) > 108.0f)
                continue;
            players.push_back(player);

            if (member.roles & lfg::PLAYER_ROLE_TANK)
                if (!tank || (member.flags & MEMBER_FLAG_MAINTANK))
                    tank = player;
            if (EncounterAura(player, Blackout))
                blackout = player;
            if (EncounterAura(player, EngulfingMagic))
                engulfed.push_back(player);
            if (player->HasAura(MeteoriteMark))
                meteor = player;
            protectedRaid |= player->HasAura(97463) || player->HasAura(70940) || player->HasAura(81782);
        }

        // Another six-second cast can start while the previous missile
        // is still in flight. Hold the old stack through that impact.
        Spell* cast = Casting(valiona) == TwilightMeteorite ? valiona->GetCurrentSpell(CURRENT_GENERIC_SPELL) : nullptr;
        if (cast)
        {
            untilMeteor = cast->GetRemainingCastTime();
            if (Unit* target = cast->m_targets.GetUnitTarget(); target && target->IsPlayer() && !Shifted(target->ToPlayer()))
                meteor = target->ToPlayer();
        }
        if (now < pull.impact && now + Milliseconds(600) >= pull.impact)
            for (Player* player : players)
                if (player->GetGUID() == pull.meteorite)
                {
                    meteor = player;
                    untilMeteor = 0;
                    break;
                }
        if (meteor && untilMeteor > 0)
        {
            pull.meteorite = meteor->GetGUID();
            pull.impact = now + Milliseconds(untilMeteor + 600);
        }

        auto atRange = [](Player* player)
        {
            return IsHealer(player) || (!IsTank(player) && PlayerbotAI::IsRanged(player, true));
        };
        ranged = atRange(bot);
        for (Player* player : players)
        {
            if (player == tank || !player->GetSession()->IsBot())
                continue;
            bool caster = atRange(player);
            if (caster && !caller)
                caller = player;
            if (ranged == caster)
            {
                if (player == bot)
                    slot = count;
                ++count;
            }
        }
        count = std::max(count, 1u);
    }

    unsigned Within(Player* center, float radius) const
    {
        return std::ranges::count_if(players, [=](Player* player) { return player->GetExactDist2d(center) <= radius; });
    }
};

struct Floor
{
    std::vector<Hazard> hazards;
    int8 lane;
    bool dazzling = false;

    Floor(WorldObject* observer, Creature* valiona) : lane(BreathLane(valiona))
    {
        // Destruction stalkers stay in the world after their visual is removed.
        for (uint32 entry : { DestructionStalker, FabulousFlames, FlameTrigger })
        {
            std::vector<Creature*> effects;
            observer->GetCreatureListWithEntryInGrid(effects, entry, observer->IsPlayer() ? 100.0f : 200.0f);
            if (entry == DestructionStalker)
            {
                std::erase_if(effects, [](Creature* effect) { return !effect->HasAura(DazzlingDestruction); });
                dazzling = !effects.empty();
                // Waves are 4.7s apart. The next warning appears while
                // the previous missiles are still in flight. Clear the
                // oldest wave before dodging the next one.
                auto remaining = [](Creature* effect)
                {
                    TempSummon* stalker = effect->ToTempSummon();
                    return stalker ? stalker->GetTimer() : 0u;
                };
                if (dazzling)
                {
                    uint32 first = remaining(*std::ranges::min_element(effects, {}, remaining));
                    std::erase_if(effects, [&](Creature* effect) { return remaining(effect) > first + 1000; });
                }
            }
            for (Creature* effect : effects)
            {
                if (entry == FlameTrigger && !effect->HasAura(TwilightFlames))
                    continue;
                hazards.push_back({ *effect, entry == FlameTrigger ? 10.0f : 14.0f });
            }
        }
    }

    bool Safe(Position const& point) const
    {
        // The outside passes ignite the whole strip through to the wall.
        float x = point.GetPositionX();
        if ((lane == 0 && x > -737.0f) || (lane == 2 && x < -746.0f) ||
            (lane == 1 && std::abs(x - Lanes[1]) < 12.0f))
            return false;
        return std::ranges::none_of(hazards, [&](Hazard const& hazard)
            { return point.GetExactDist2d(hazard.center) < hazard.radius; });
    }

    // Keep every participant's choice of a shared destination deterministic.
    // Only search the flat part of the hall, clear of both sets of stairs.
    Position Clear(Position goal) const
    {
        goal.m_positionX = std::clamp(goal.GetPositionX(), -770.0f, -712.0f);
        goal.m_positionY = std::clamp(goal.GetPositionY(), -715.0f, -652.0f);
        goal.m_positionZ = Center.GetPositionZ();
        if (Safe(goal))
            return goal;
        for (float d = 3.0f; d < 70.0f; d += 3.0f)
            for (unsigned i = 0; i < 24; ++i)
            {
                Position point = Offset(goal, i * Pi / 12.0f, d);
                if (point.GetPositionX() >= -770.0f && point.GetPositionX() <= -712.0f &&
                    std::abs(point.GetPositionY() - Center.GetPositionY()) < 31.0f && Safe(point))
                    return point;
            }
        return goal;
    }
};

Tactic ExitRealm(Player* bot, Floor const& floor)
{
    std::vector<Creature*> portals;
    bot->GetCreatureListWithEntryInGrid(portals, Portal, 210.0f);
    Creature* exit = nullptr;
    for (Creature* portal : portals)
        if (portal->IsAlive() && portal->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) && floor.Safe(*portal))
            if (!exit || bot->GetExactDist(portal) < bot->GetExactDist(exit))
                exit = portal;

    if (exit && bot->GetExactDist(exit) < 5.0f && floor.Safe(*bot) &&
        bot->GetNPCIfCanInteractWith(exit->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
        return Tactic::SpellClick(exit);

    // The portals shrink and relocate. Re-evaluate the nearest one and
    // steer around the moving orbs on the next few yards of the route.
    std::vector<Hazard> orbs;
    AddHazards(bot, orbs, UnstableTwilight, 4.0f);
    if (Tactic step = Avoid(bot, orbs); step.response == Response::Move)
        return step;
    if (!exit)
        return { Response::PauseDamage, {}, {}, 0, true };

    float angle = bot->GetAngle(exit);
    float distance = std::min(11.0f, bot->GetExactDist2d(exit));
    for (int i : { 0, 1, -1, 2, -2, 3, -3, 4, -4, 5, -5 })
    {
        Position point = Offset(*bot, angle + i * Pi / 10.0f, distance);
        point.m_positionZ = bot->GetPositionZ();
        if (ClearApproach(*bot, point, orbs))
            if (Tactic move = TakeCover(bot, point, 0.7f); move.response == Response::Move)
                return move;
    }
    return TakeCover(bot, exit->GetPosition());
}

Tactic EscapeBreath(Player* bot, Creature* valiona, Floor const& floor)
{
    // Valiona faces the selected player. Cross the nearest edge of
    // her frontal half-plane as soon as she turns.
    float angle = valiona->GetOrientation();
    float projection = valiona->GetExactDist2d(bot) * std::cos(valiona->GetAngle(bot) - angle);
    if (projection < -1.5f)
        return {};

    Position goal = Offset(*bot, angle + Pi, projection + 5.0f);
    // The channel ticks five times after the wind-up. Even ranged
    // players can get behind her in time to avoid most of the ticks.
    // Use the distance falloff only beyond a full channel's run.
    if (projection > 40.0f && !IsTank(bot))
    {
        Position far = floor.Clear(Offset(*valiona, valiona->GetAngle(bot), 46.0f));
        if (valiona->GetExactDist2d(far) <= valiona->GetExactDist2d(bot))
            return {};
        goal = far;
    }
    return TakeCover(bot, floor.Clear(goal), 1.0f);
}

Tactic SpreadMagic(Player* bot, Raid const& raid, Floor floor)
{
    for (Player* ally : raid.players)
        if (ally != bot)
            floor.hazards.push_back({ *ally, 12.0f });

    if (floor.Safe(*bot))
        return {};
    // Stop spells and auto-attacks if no clear position is reachable.
    Position clear = floor.Clear(*bot);
    if (floor.Safe(clear))
        if (Tactic move = TakeCover(bot, clear, 1.0f); move.response == Response::Move)
            return move;
    return { Response::PauseDamage, {}, {}, 0, true };
}

Position TankSpot(Player* bot, Creature* dragon, Floor const& floor)
{
    Position anchor = Center;
    float reach = dragon->GetCombatReach() + 2.0f;
    // On the second landing Valiona may be on either set of stairs.
    anchor.m_positionY += dragon->GetPositionY() < Center.GetPositionY() - 15.0f ? reach : -reach;
    if (!floor.Safe(Center))
    {
        Position clear = floor.Clear(Center);
        anchor = Offset(clear, Center.GetAngle(clear), reach);
    }
    // Stand well into the next lane so the dragon follows out of the fire.
    if (floor.lane >= 0)
    {
        if (floor.lane == 1)
            anchor.m_positionX = bot->GetPositionX() < Lanes[1] ? -766.0f : -716.0f;
        else
            anchor.m_positionX = floor.lane == 0 ? -754.0f : -728.0f;
    }
    return floor.Clear(anchor);
}

Position Spread(Creature* dragon, Raid const& raid, Floor const& floor, bool valiona)
{
    float fraction = (raid.slot + 0.5f) / raid.count;
    if (raid.ranged)
    {
        // Stay close enough to cross behind Valiona during her wind-up.
        float radius = valiona ? std::clamp(raid.count * 1.45f, 21.0f, 26.0f) : 26.0f;
        Position point = Offset(valiona ? dragon->GetPosition() : Center, fraction * 2.0f * Pi, radius);
        if (dragon->GetExactDist2d(point) > 28.0f + dragon->GetCombatReach())
            point = Offset(*dragon, dragon->GetAngle(&point), 24.0f);
        return floor.Clear(point);
    }

    // The second tank joins the melee ring on normal difficulty.
    float facing = raid.tank ? dragon->GetAngle(raid.tank) : dragon->GetOrientation();
    float angle = facing + Pi + (fraction - 0.5f) * 1.65f * Pi;
    Position point = Offset(*dragon, angle, dragon->GetCombatReach() + 0.5f);
    if (!floor.Safe(point))
        for (int step = 1; step <= 12; ++step)
            for (float direction : { -1.0f, 1.0f })
            {
                Position alternate = Offset(*dragon, angle + direction * step * Pi / 12, 10.5f);
                if (floor.Safe(alternate))
                    return alternate;
            }
    return floor.Clear(point);
}

Position MeetingPoint(Player* marked, Creature* dragon, Raid const& raid, Floor const& floor)
{
    // A human may choose a different stack location. Follow their marker.
    if (!marked->GetSession()->IsBot() || marked == raid.tank)
        return floor.Clear(*marked);
    // Keep a common landmark while the tank moves Theralion out of a
    // pool. Otherwise the stack chases his turning back across the room.
    if (raid.tank && raid.tank->GetSession()->IsBot())
        return floor.Clear(Offset(Center, Pi / 2, 5.5f));
    float facing = raid.tank ? dragon->GetAngle(raid.tank) : dragon->GetOrientation();
    return floor.Clear(Offset(*dragon, facing + Pi, 5.5f));
}

Tactic Heal(PlayerbotAI* ai, Raid const& raid, bool danger)
{
    Player* bot = ai->GetBot();
    Player* patient = nullptr;
    unsigned injured = 0;
    for (Player* player : raid.players)
    {
        if (player == raid.blackout || !bot->IsWithinDistInMap(player, 39.0f) || !bot->IsWithinLOSInMap(player))
            continue;

        injured += player->HealthBelowPct(75);
        if (player->HealthBelowPct(danger || player == raid.tank ? 94 : 85) &&
            (!patient || player->GetHealthPct() < patient->GetHealthPct()))
            patient = player;
    }
    if (!patient)
        return Tactic::Hold();
    if (!raid.blackout && injured >= 3 && patient->HealthAbovePct(40))
        if (Tactic group = CastAvailable(ai, patient, { 34861, 48438, 1064, 82327 }); group.response == Response::Cast)
            return group;
    if (Tactic heal = HealFocusedTarget(ai, patient, danger || patient == raid.tank); heal.response == Response::Cast)
        return heal;
    return Tactic::Hold();
}

Tactic Soak(PlayerbotAI* ai, Creature* dragon, Raid const& raid, Floor const& floor)
{
    Player* bot = ai->GetBot();
    Player* marked = raid.blackout ? raid.blackout : raid.meteor;
    if (!marked || (bot == raid.tank && bot != marked))
        return {};

    // Bring the whole group for Blackout. Melee and the marked player
    // take Meteorite, with ranged backup for a caster-heavy group.
    if (raid.meteor && !raid.blackout && bot != marked && raid.ranged && raid.slot >= 3)
        return {};
    Position goal = MeetingPoint(marked, dragon, raid, floor);
    // Stage at the safe edge of a pool. If the mark is still outside
    // the group just before impact, close the remaining gap together.
    if (!raid.blackout && raid.untilMeteor < 2500 && marked->GetExactDist2d(goal) > 3.5f)
        goal = Offset(*marked, marked->GetAngle(&goal), 3.5f);
    if (Tactic move = TakeCover(bot, goal, 1.5f); move.response == Response::Move)
        return move;

    if (EncounterAura(bot, EngulfingMagic) && raid.Within(bot, 11.5f) > 1)
        return { Response::PauseDamage, {}, {}, 0, true };
    if (raid.blackout)
    {
        Aura* aura = EncounterAura(marked, Blackout);
        unsigned needed = bot->GetMap()->Is25ManRaid() ? 13 : 6;
        unsigned together = raid.Within(marked, 7.5f);
        if (!raid.protectedRaid && together >= 4)
            if (Tactic cd = CastAvailable(ai, bot, { 97462, 70940 }); cd.response == Response::Cast)
                return cd;
        if (aura && (together >= std::min<unsigned>(needed, raid.players.size()) ||
            (aura->GetDuration() < 2200 && together >= 3)))
            if (Tactic dispel = DispelAlly(ai, marked); dispel.response == Response::Cast)
                return dispel;
    }
    if (IsHealer(bot))
        return Heal(ai, raid, true);
    return Tactic::Focus(dragon);
}

Tactic MultiDot(PlayerbotAI* ai, Creature* airborne)
{
    Player* bot = ai->GetBot();
    if (!bot->IsValidAttackTarget(airborne) || !bot->IsWithinLOSInMap(airborne))
        return {};
    // Damage to either sibling counts towards their shared health.
    for (uint32 spell : { 589, 172, 8921, 93402, 8050, 44457, 1978 })
        if (bot->HasSpell(spell) && !airborne->HasAura(spell, bot->GetGUID()))
            if (Tactic dot = CastAvailable(ai, airborne, { spell }); dot.response == Response::Cast)
                return dot;
    return {};
}
}

bool BlockValionaTheralionAction(Player* bot, Action* action, Tactic const& tactic)
{
    if (Shifted(bot))
        return true;

    auto* cast = dynamic_cast<CastSpellAction*>(action);
    if (!cast)
        return false;
    // Generic cleanses, mass dispels and healing through the absorb can
    // all detonate Blackout while the rest of the group is still moving.
    std::string const spell = cast->getSpell();
    if (spell == "mass dispel" || spell == "dispel magic" || spell == "cleanse" ||
        spell == "cleanse spirit" || spell == "remove corruption" || spell == "rallying cry" || spell == "divine guardian")
        return true;
    if (IsHealer(bot) && bot->GetGroup())
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
            if (Player* player = bot->GetMap()->GetPlayer(member.guid))
                if (EncounterAura(player, Blackout))
                    return true;

    if (Unit* target = cast->GetTarget())
    {
        if (target->IsPlayer() && EncounterAura(target, Blackout))
            return true;
        if (tactic.response == Response::Focus && target->IsCreature() &&
            target->GetGUID() != tactic.target && bot->IsHostileTo(target))
            return true;
    }
    return false;
}

Tactic HandleValionaTheralion(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Group* group = bot->GetGroup();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || instance->GetBossState(DragonSiblings) != IN_PROGRESS || bot->GetMap()->IsHeroic() ||
        !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) ||
        ai->HasStrategy("stay", ai->GetState()) || bot->GetExactDist2d(Center) > 108.0f)
        return {};

    Creature* valiona = instance->GetCreature(Valiona);
    Creature* theralion = instance->GetCreature(Theralion);
    if (!valiona || !theralion)
        return {};

    // A portal under Deep Breath would send the bot right back. Check
    // the other side from Theralion's phase before choosing an exit.
    if (Shifted(bot))
        return ExitRealm(bot, Floor(theralion, valiona));

    auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
    if (!trigger)
        return {};
    TwilightPull& pull = trigger->GetTwilightPull();
    if (pull.valiona != valiona->GetGUID() || pull.instance != bot->GetInstanceId())
    {
        pull = {};
        pull.valiona = valiona->GetGUID();
        pull.instance = bot->GetInstanceId();
    }

    Raid raid(bot, valiona, pull);
    // A heal already in progress when Blackout lands can consume the
    // absorb before the group has reached the marked player.
    if (raid.blackout && IsHealer(bot))
        if (Spell* cast = bot->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            if (cast->GetRemainingCastTime() > 0 && cast->m_targets.GetUnitTargetGUID() == raid.blackout->GetGUID())
                return { Response::PauseDamage, {}, {}, 0, true };

    Floor floor(bot, valiona);
    if (floor.lane != pull.announcedLane)
    {
        pull.announcedLane = floor.lane;
        if (floor.lane >= 0 && raid.caller == bot && ai->HasRealPlayerMaster())
            ai->TellMasterNoFacing(Warnings[floor.lane]);
    }

    bool main = bot == raid.tank;
    Creature* dragon = Grounded(valiona) ? valiona : Grounded(theralion) ? theralion : nullptr;
    if (main && dragon && dragon->GetVictim() != bot && Casting(dragon) != DevouringFlames)
        if (Tactic taunt = CastAvailable(ai, dragon, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;

    // A player with both debuffs must still share Meteorite. Stop
    // attacking and healing until they can separate again.
    bool engulfed = EncounterAura(bot, EngulfingMagic);
    for (Player* player : raid.engulfed)
        if (player != bot && player != raid.meteor)
            floor.hazards.push_back({ *player, 11.5f });

    // Leave burning ground in the direction of the shared stack. Breaking
    // away individually can strand the marked player on the far side.
    if (dragon && Casting(valiona) != DevouringFlames && (!engulfed || bot == raid.meteor))
        if (Tactic soak = Soak(ai, dragon, raid, floor); soak.response != Response::None)
            return soak;

    if (!floor.Safe(*bot))
    {
        Position escape = main && dragon ? TankSpot(bot, dragon, floor) : floor.Clear(*bot);
        if (Tactic move = TakeCover(bot, escape, 0.8f); move.response == Response::Move)
            return move;
    }
    if (!dragon)
        return { Response::PauseDamage, {}, {}, 0, true };

    if (Casting(valiona) == DevouringFlames)
    {
        if (Tactic escape = EscapeBreath(bot, valiona, floor); escape.response == Response::Move)
            return escape;
        if (bot->HealthBelowPct(70))
            if (Tactic save = TankCooldown(ai, false); save.response == Response::Cast)
                return save;
        return IsHealer(bot) ? Heal(ai, raid, true) : Tactic::Focus(dragon);
    }

    if (engulfed && bot != raid.meteor)
    {
        if (Tactic isolate = SpreadMagic(bot, raid, floor); isolate.response != Response::None)
            return isolate;
        return IsHealer(bot) ? Heal(ai, raid, true) : Tactic::Focus(dragon);
    }
    if (main && bot->HealthBelowPct(65))
        if (Tactic cd = TankCooldown(ai, bot->HealthBelowPct(45)); cd.response == Response::Cast)
            return cd;

    Position spot = main ? TankSpot(bot, dragon, floor) : Spread(dragon, raid, floor, dragon == valiona);
    // Do not cross a live circle or the burning lane to resume formation.
    if ((floor.dazzling && !ClearApproach(*bot, spot, floor.hazards)) ||
        (floor.lane >= 0 && (bot->GetPositionX() - Lanes[floor.lane]) * (spot.GetPositionX() - Lanes[floor.lane]) < 0))
        spot = bot->GetPosition();

    if (IsHealer(bot))
        if (Tactic heal = Heal(ai, raid, false); heal.response == Response::Cast)
            return heal;
    if (Tactic move = PositionAt(bot, spot, 2.0f); move.response == Response::Move)
        return move;

    if (raid.tank && dragon->GetVictim() == raid.tank)
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;
    if (IsHealer(bot))
        return Tactic::Hold();

    if (!main && IsTank(bot) && raid.tank)
    {
        auto const& threat = dragon->GetThreatManager();
        if (threat.GetThreat(bot) >= 0.8f * threat.GetThreat(raid.tank))
            return { Response::PauseDamage, {}, {} };
    }
    if (bot->GetVictim() == dragon)
    {
        if (Tactic burst = BurstDamage(ai, dragon); burst.response == Response::Cast)
            return burst;
        if (raid.ranged)
            if (Tactic dot = MultiDot(ai, dragon == valiona ? theralion : valiona); dot.response == Response::Cast)
                return dot;
    }
    return Tactic::Focus(dragon);
}
}
