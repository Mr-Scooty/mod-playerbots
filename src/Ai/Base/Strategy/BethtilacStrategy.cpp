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
#include "LastMovementValue.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MovementTypedefs.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "SpellAuras.h"
#include "ThreatManager.h"
#include "Vehicle.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>
#include <vector>


namespace CataclysmDungeons
{
namespace
{
enum Encounter : uint32
{
    Bethtilac      = 0,
    Spinner        = 52524,
    Filament       = 53082,
    Drone          = 52581,
    Spiderling     = 52447,
    WebRip         = 53474,
    Devastation    = 99052,
    LeechVenom     = 99411,
    WidowsKiss     = 99476,
    KissDebuff     = 99506,
    Frenzy         = 99497
};

Position const Web = { 63.7014f, 387.3229f, 109.53f };
Position const Below = { 63.7014f, 387.3229f, 74.6f };
Position const Rally = { 62.0f, 389.0f, 74.1f };
Position const DroneTank = { 53.0f, 380.0f, 74.1f };

bool Upstairs(Unit* unit)
{
    return unit->GetPositionZ() >= 87.0f;
}

bool Climbing(Player* player)
{
    Unit* vehicle = player->GetVehicleBase();
    return Upstairs(player) || (vehicle && vehicle->GetEntry() == Filament);
}

Position Offset(Position const& from, float angle, float distance)
{
    return { from.GetPositionX() + distance * std::cos(angle), from.GetPositionY() + distance * std::sin(angle),
        from.GetPositionZ() };
}

struct Raid
{
    std::vector<Player*> members;
    std::vector<Player*> web;
    Player* main = nullptr;
    Player* off = nullptr;
    unsigned lane = 0;
    bool ranged;
    bool protectedRaid = false;

    explicit Raid(Player* bot) : ranged(!IsTank(bot) && PlayerbotAI::IsRanged(bot, true))
    {
        std::vector<Player*> healers;
        std::vector<Player*> melee;
        unsigned shooters = 0;
        for (Group::MemberSlot const& slot : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(slot.guid);
            if (!player || !player->IsAlive() || player->IsBeingTeleported() || player->GetExactDist2d(Rally) > 70.0f)
                continue;

            members.push_back(player);
            protectedRaid |= player->HasAura(97463) || player->HasAura(70940) || player->HasAura(98007) ||
                Casting(player) == 740 || Casting(player) == 64843;
            if (IsTank(player))
            {
                if (!main || (slot.flags & MEMBER_FLAG_MAINTANK))
                {
                    off = main;
                    main = player;
                }
                else if (!off)
                    off = player;
            }
            else if (IsHealer(player))
                healers.push_back(player);
            else if (player->GetSession()->IsBot())
            {
                if (!PlayerbotAI::IsRanged(player, true))
                    melee.push_back(player);
                else
                {
                    if (bot == player)
                        lane = shooters % 4;
                    ++shooters;
                }
            }
        }

        // Reserve the first thread for the main tank, including a human
        // main tank. Human healers and DPS decide independently whether to go.
        if (!main)
            return;
        web.push_back(main);
        bool large = bot->GetMap()->Is25ManRaid();
        unsigned healing = large ? 2 : 1;
        for (Player* healer : healers)
            if (!healer->GetSession()->IsBot() && Climbing(healer) && healing)
                --healing;
        for (Player* healer : healers)
            if (healer->GetSession()->IsBot() && healing && web.size() < healers.size())
            {
                web.push_back(healer);
                --healing;
            }

        if (web.size() == 1 && healing)
            return;
        // Keep a ground contingent even if this group is unusually melee-heavy.
        std::size_t ground = large ? 5 : 2;
        std::size_t reserved = ground > shooters ? ground - shooters : 0;
        for (std::size_t i = 0; i + reserved < melee.size() && i < (large ? 6u : 2u); ++i)
            web.push_back(melee[i]);
    }

    Player* NextRider() const
    {
        for (Player* player : web)
            if (!Climbing(player))
                return player;
            else if (player == main && main->GetVehicle())
                return nullptr;
        return nullptr;
    }
};

Tactic Taunt(PlayerbotAI* ai, Creature* enemy)
{
    return CastAvailable(ai, enemy, { 355, 62124, 56222, 6795 });
}

Tactic Strike(PlayerbotAI* ai, Creature* target)
{
    Player* bot = ai->GetBot();
    if (bot->GetVictim() == target && (!bot->isMoving() || bot->IsWithinMeleeRange(target)))
    {
        if (Tactic hit = DirectDamage(ai, target); hit.response == Response::Cast)
            return hit;
        if (bot->getClass() == CLASS_MAGE)
            if (Tactic fire = CastAvailable(ai, target, { 133, 2948 }); fire.response == Response::Cast)
                return fire;
    }
    return Tactic::Focus(target);
}

Tactic HealLevel(PlayerbotAI* ai, Raid const& raid, Player* tank, bool heavy, Creature* help)
{
    Player* bot = ai->GetBot();
    Player* lowest = nullptr;
    unsigned injured = 0;
    for (Player* ally : raid.members)
        if (Upstairs(ally) == Upstairs(bot) && !ally->GetVehicle() && bot->IsWithinDistInMap(ally, 39.0f) &&
            ally->HealthBelowPct(92) && bot->IsWithinLOSInMap(ally))
        {
            if (!lowest || ally->GetHealthPct() < lowest->GetHealthPct())
                lowest = ally;
            if (ally->HealthBelowPct(80))
                ++injured;
        }

    if (tank && tank->HealthBelowPct(heavy ? 80 : 65) && bot->IsWithinDistInMap(tank, 39.0f) &&
        Upstairs(tank) == Upstairs(bot) && bot->IsWithinLOSInMap(tank))
        if (Tactic heal = HealFocusedTarget(ai, tank, true); heal.response == Response::Cast)
            return heal;

    if (injured >= 3)
    {
        if (heavy && !raid.protectedRaid && injured >= raid.members.size() / 2)
            if (Tactic cd = CastAvailable(ai, bot, { 98008, 740, 64843, 31884 }); cd.response == Response::Cast)
                return cd;
        if (Tactic area = CastAvailable(ai, lowest, { 48438, 34861, 1064, 596, 82327 }); area.response == Response::Cast)
            return area;
    }

    if (lowest)
        if (Tactic heal = HealFocusedTarget(ai, lowest, heavy); heal.response == Response::Cast)
            return heal;
    if (!lowest && help && bot->GetPower(POWER_MANA) > bot->GetMaxPower(POWER_MANA) / 2)
        if (Tactic assist = CastAvailable(ai, help, { 585, 403, 5176 }); assist.response == Response::Cast)
            return assist;
    return Tactic::Hold();
}

// Pick the same clear flank for the whole melee group. Never return to a
// previous stack point while its Web Rip is still active.
Tactic WebPosition(Player* bot, bool tank, bool healer, bool leech)
{
    std::vector<Hazard> holes;
    AddHazards(bot, holes, WebRip, 8.0f);
    float angle = tank ? 0.0f : float(M_PI);
    if (healer)
        angle = float(M_PI_2);

    // A leeching Drone has a much smaller melee reach than the boss.
    float radius = leech ? 4.5f : 11.0f;
    bool danger = std::ranges::any_of(holes, [&](Hazard const& h) { return bot->GetExactDist2d(h.center) < h.radius; });
    for (int i = 0; i < 12; ++i)
    {
        Position spot = Offset(Web, angle + i * float(M_PI / 6), radius);
        if (std::ranges::any_of(holes, [&](Hazard const& h) { return spot.GetExactDist2d(h.center) < h.radius; }))
            continue;
        if (Tactic move = PositionAt(bot, spot, leech ? 0.8f : 1.5f); move.response == Response::Move)
            return danger ? Tactic::Dodge(move.point) : move;
        else if (move.response == Response::Hold)
            break;
    }
    return {};
}

Tactic OnWeb(PlayerbotAI* ai, Raid const& raid, Creature* boss, bool leave)
{
    Player* bot = ai->GetBot();
    if (leave)
    {
        if (bot->GetExactDist2d(Web) > 4.0f)
            return Tactic::Dodge(Web);
        return Tactic::Jump(Below);
    }

    Creature* leech = nullptr;
    if (boss->HasAura(LeechVenom))
    {
        std::vector<Creature*> drones;
        bot->GetCreatureListWithEntryInGrid(drones, Drone, 40.0f);
        for (Creature* drone : drones)
            if (drone->IsAlive() && Upstairs(drone) && boss->HasAura(LeechVenom, drone->GetGUID()))
            {
                leech = drone;
                break;
            }
    }
    bool melee = bot != raid.main && !IsHealer(bot);
    if (Tactic move = WebPosition(bot, bot == raid.main, IsHealer(bot), melee && leech); move.response == Response::Move)
        return move;

    if (IsHealer(bot))
        return HealLevel(ai, raid, raid.main, true, leech ? leech : boss);

    if (bot == raid.main)
    {
        if (boss->GetVictim() != bot)
            if (Tactic taunt = Taunt(ai, boss); taunt.response == Response::Cast)
                return taunt;
        if (bot->HealthBelowPct(70))
            if (Tactic cd = TankCooldown(ai, bot->HealthBelowPct(45)); cd.response == Response::Cast)
                return cd;
    }
    else if (leech && bot->IsWithinMeleeRange(leech))
        return Strike(ai, leech);

    return Strike(ai, boss);
}

Tactic Board(Player* bot)
{
    Creature* strand = nullptr;
    std::vector<Creature*> threads;
    bot->GetCreatureListWithEntryInGrid(threads, Filament, 65.0f);
    for (Creature* silk : threads)
        if (silk->IsAlive() && !Upstairs(silk) && silk->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) &&
            silk->GetVehicleKit() && !silk->GetVehicleKit()->GetPassenger(0) && bot->IsWithinLOSInMap(silk) &&
            (!strand || bot->GetExactDist2d(silk) < bot->GetExactDist2d(strand)))
            strand = silk;
    if (!strand)
        return {};

    if (bot->GetExactDist(strand) < 4.0f)
        return Tactic::SpellClick(strand);
    return Tactic::Dodge(strand->GetPosition());
}

// Look at actual waves instead of estimating spawn times. A hanging
// Spinner is a valid taunt target even though it is well above the floor.
struct Ground
{
    Creature* hanging = nullptr;
    Creature* down = nullptr;
    Creature* drone = nullptr;
    Creature* loose = nullptr;
    Creature* small = nullptr;
    float danger = 100.0f;
    bool pack = false;

    Ground(Player* bot, Raid const& raid, Creature* boss, bool final)
    {
        std::vector<Creature*> spinners;
        bot->GetCreatureListWithEntryInGrid(spinners, Spinner, 65.0f);
        for (Creature* spinner : spinners)
        {
            if (!spinner->IsAlive() || !bot->IsValidAttackTarget(spinner))
                continue;
            Creature*& target = spinner->IsGravityDisabled() ? hanging : down;
            if (!target || spinner->GetHealth() < target->GetHealth() ||
                (spinner->GetHealth() == target->GetHealth() && spinner->GetGUID() < target->GetGUID()))
                target = spinner;
        }

        std::vector<Creature*> drones;
        bot->GetCreatureListWithEntryInGrid(drones, Drone, 65.0f);
        for (Creature* add : drones)
            if (add->IsAlive() && !Upstairs(add) && bot->IsValidAttackTarget(add))
            {
                if (!drone || add->GetPower(POWER_ENERGY) < drone->GetPower(POWER_ENERGY))
                    drone = add;
                if (add->GetVictim() != raid.off && (!loose || add->GetPower(POWER_ENERGY) > loose->GetPower(POWER_ENERGY)))
                    loose = add;
            }

        if (IsHealer(bot) || (IsTank(bot) && (bot != raid.off || !drone)))
            return;

        // Ranged players cover different approaches. Once a wave gets
        // close to a consumer everyone helps, regardless of lane.
        std::vector<Creature*> spiders;
        bot->GetCreatureListWithEntryInGrid(spiders, Spiderling, 49.0f);
        float best = 100.0f;
        for (Creature* spider : spiders)
        {
            if (!spider->IsAlive() || Upstairs(spider) || !bot->IsValidAttackTarget(spider) ||
                spider->GetExactDist2d(Rally) > 46.0f)
                continue;

            float distance = final ? spider->GetExactDist2d(boss) : spider->GetExactDist2d(Rally);
            for (Creature* consumer : drones)
                if (consumer->IsAlive() && !Upstairs(consumer))
                    distance = std::min(distance, spider->GetExactDist2d(consumer));
            float score = distance;
            if (raid.ranged && bot->GetMap()->Is25ManRaid() && distance > 14.0f)
            {
                unsigned side = unsigned(Rally.GetAngle(spider) * (2.0f / float(M_PI))) % 4;
                if (raid.lane != side)
                    score += 12.0f;
            }
            if (score < best && bot->IsWithinLOSInMap(spider))
            {
                small = spider;
                danger = distance;
                best = score;
            }
        }
        if (small)
            pack = std::ranges::any_of(spiders, [&](Creature* other)
                { return other != small && other->IsAlive() && other->GetExactDist2d(small) < 9.0f; });
    }
};

Tactic AttackAdd(PlayerbotAI* ai, Raid const& raid, Ground const& floor, Creature* target)
{
    Player* bot = ai->GetBot();
    bool swarm = target == floor.small;
    if (swarm && floor.pack)
    {
        if (Tactic trap = LaunchIceTrap(ai, target); trap.response == Response::Cast)
        {
            if (trap.target.IsEmpty() && floor.drone)
                trap.point = Offset(*target, target->GetAngle(floor.drone), 4.0f);
            return trap;
        }
        if (bot->GetExactDist(target) < 8.0f)
            if (Tactic stun = CastAvailable(ai, bot, { 122, 46968 }); stun.response == Response::Cast)
                return stun;
    }

    if (raid.ranged)
    {
        float distance = bot->GetDistance(target);
        if (distance > 32.0f && !swarm)
        {
            Position dest = Offset(Rally, Rally.GetAngle(target), std::min(19.0f, target->GetExactDist2d(Rally)));
            if (Tactic move = PositionAt(bot, dest, 2.0f); move.response == Response::Move)
                return move;
        }
        if (distance < 6.0f && bot->getClass() == CLASS_HUNTER)
        {
            Position dest = Offset(*target, target->GetAngle(Rally), 12.0f);
            dest.m_positionZ = Rally.GetPositionZ();
            if (Tactic move = PositionAt(bot, dest); move.response == Response::Move)
                return move;
        }
    }
    else if (!bot->IsWithinMeleeRange(target) || (target == floor.drone && target->HasInArc(float(M_PI), bot)))
    {
        // Approach the back of the Drone, away from Boiling Spatter.
        float angle = target == floor.drone ? target->GetOrientation() + float(M_PI) : target->GetAngle(Rally);
        Position dest = Offset(*target, angle, target->GetCombatReach() + 1.0f);
        if (Tactic move = PositionAt(bot, dest); move.response == Response::Move)
            return move;
    }

    if (swarm && bot->GetVictim() == target)
    {
        if (floor.pack)
        {
            if (!raid.ranged && bot->IsWithinMeleeRange(target))
                if (Tactic aoe = CastAvailable(ai, bot, { 51723, 1680, 53385, 48721, 779, 62078, 6343, 77758, 26573 });
                    aoe.response == Response::Cast)
                    return aoe;
            if (Tactic chain = CastAvailable(ai, target, { 2643, 48045, 421 }); chain.response == Response::Cast)
                return chain;
            if (Tactic area = CastAvailable(ai, target, { 11113, 10, 5740, 16914, 61882 }); area.response == Response::Cast)
            {
                // Lead the pack so the channel covers its approach to the Drone.
                Position aim = target->GetPosition();
                if (floor.drone && target->isMoving())
                    aim = Offset(aim, aim.GetAngle(floor.drone), std::min(5.0f, aim.GetExactDist2d(floor.drone)));
                return { Response::Cast, aim, {}, area.spellId };
            }
        }

        if (!target->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED))
            if (Tactic slow = CastAvailable(ai, target, { 5116, 45524, 116 }); slow.response == Response::Cast)
                return slow;
    }
    return Strike(ai, target);
}

Tactic FloorTeam(PlayerbotAI* ai, Raid const& raid, Ground const& floor, bool needSilk)
{
    Player* bot = ai->GetBot();
    Creature* drone = floor.drone;
    if (bot == raid.off && drone)
    {
        if (floor.loose)
            if (Tactic taunt = Taunt(ai, floor.loose); taunt.response == Response::Cast)
                return taunt;

        if (needSilk && floor.hanging && !floor.loose)
            if (Tactic taunt = Taunt(ai, floor.hanging); taunt.response == Response::Cast)
                return taunt;

        if (bot->HealthBelowPct(65))
            if (Tactic cd = TankCooldown(ai, bot->HealthBelowPct(40)); cd.response == Response::Cast)
                return cd;
        // Move along the outer side of the stack to buy the ranged group
        // another volley when a wave is about to reach the Drone.
        Position hold = DroneTank;
        if (floor.small && floor.danger < 19.0f)
        {
            Position west(44.0f, 390.0f, 74.1f);
            Position south(62.0f, 371.0f, 74.1f);
            hold = floor.small->GetExactDist2d(west) > floor.small->GetExactDist2d(south) ? west : south;
        }
        else if (drone->GetVictim() == bot && drone->GetExactDist2d(Rally) < 15.0f &&
            drone->GetExactDist2d(Rally) > 4.0f)
            hold = Offset(*drone, Rally.GetAngle(drone), 4.0f);

        if (Tactic move = PositionAt(bot, hold, 2.0f); move.response == Response::Move)
            return move;
        if (floor.loose && bot->IsWithinMeleeRange(floor.loose))
            return Strike(ai, floor.loose);
        if (!bot->IsWithinMeleeRange(drone))
            if (Tactic tag = CastAvailable(ai, drone, { 57755, 31935, 45477, 33745 }); tag.response == Response::Cast)
                return tag;
        return Strike(ai, drone);
    }

    if (floor.hanging && !IsHealer(bot) && (needSilk || !drone))
        if (Tactic taunt = Taunt(ai, floor.hanging); taunt.response == Response::Cast)
            return taunt;

    if (IsHealer(bot))
    {
        if (Tactic move = PositionAt(bot, Rally, 6.0f); move.response == Response::Move)
            return move;
        Creature* help = floor.down ? floor.down : floor.hanging;
        return HealLevel(ai, raid, raid.off, false, needSilk && help ? help : drone);
    }

    Creature* target = nullptr;
    if (floor.small && (floor.danger < 12.0f || (raid.ranged && floor.danger < 35.0f)))
        target = floor.small;
    else if (raid.ranged && floor.hanging && needSilk)
        target = floor.hanging;
    // Downed Spinners still occupy spawn slots. Finish one together
    // before the next wave instead of splitting damage across both.
    else if (floor.down && (needSilk || floor.down->HealthBelowPct(30)))
        target = floor.down;
    else if (drone)
        target = drone;
    else if (floor.down)
        target = floor.down;
    else if (raid.ranged && floor.hanging)
        target = floor.hanging;

    if (target)
        return AttackAdd(ai, raid, floor, target);
    if (Tactic move = PositionAt(bot, Rally, 4.0f); move.response == Response::Move)
        return move;
    return { Response::PauseDamage, {}, {} };
}

bool Kissed(Player* player)
{
    return player && (EncounterAura(player, WidowsKiss) || EncounterAura(player, KissDebuff));
}

Tactic FinalPhase(PlayerbotAI* ai, Raid const& raid, Ground const& floor, Creature* boss, BethtilacPull& pull)
{
    Player* bot = ai->GetBot();
    // Keep the new assignment when the debuff expires. Otherwise the
    // previous tank immediately takes the next Kiss as well.
    if (Kissed(raid.main))
        pull.relieved = raid.main->GetGUID();
    else if (Kissed(raid.off))
        pull.relieved = raid.off->GetGUID();

    Player* active = raid.main;
    if (raid.main && raid.off && raid.main->GetGUID() == pull.relieved)
        active = raid.off;

    Aura* frenzy = EncounterAura(boss, Frenzy);
    bool heavy = frenzy && frenzy->GetStackAmount() >= 8;
    bool burn = !boss->HealthAbovePct(30);
    if (heavy && !raid.protectedRaid && (burn || bot->HealthBelowPct(60)))
        if (Tactic cd = CastAvailable(ai, bot, { 97462, 70940, 31821 }); cd.response == Response::Cast)
            return cd;
    if (IsTank(bot))
    {
        if (bot == active && boss->GetVictim() != bot && !Kissed(bot))
            if (Tactic taunt = Taunt(ai, boss); taunt.response == Response::Cast)
                return taunt;

        // A triangle keeps both tanks outside the ten-yard splash of
        // the other tank and the raid, within Beth'tilac's melee reach.
        Position spot = Offset(*boss, bot == raid.main ? 0.0f : float(M_PI * 2 / 3), 13.0f);
        if (Tactic move = PositionAt(bot, spot, 2.0f); move.response == Response::Move)
            return Kissed(bot) ? Tactic::Dodge(move.point) : move;

        if (bot == active || boss->GetVictim() == bot)
        {
            if (heavy || bot->HealthBelowPct(70) || Kissed(bot))
                if (Tactic cd = TankCooldown(ai, burn || bot->HealthBelowPct(50)); cd.response == Response::Cast)
                    return cd;
        }
        else if (active)
        {
            auto const& threat = boss->GetThreatManager();
            if (Kissed(bot) || threat.GetThreat(bot) >= 0.75f * threat.GetThreat(active))
                return { Response::PauseDamage, {}, {} };
        }
        return Strike(ai, boss);
    }

    if (!IsHealer(bot))
    {
        if (floor.small)
            return AttackAdd(ai, raid, floor, floor.small);
        if (floor.drone)
            return AttackAdd(ai, raid, floor, floor.drone);
        if (floor.down && floor.down->GetExactDist2d(boss) < 35.0f)
            return AttackAdd(ai, raid, floor, floor.down);
        if (floor.hanging && raid.ranged)
            return AttackAdd(ai, raid, floor, floor.hanging);
    }

    float radius = bot->getClass() == CLASS_HUNTER ? 24.0f : 13.0f;
    Position stack = Offset(*boss, float(M_PI * 4 / 3), radius);
    if (Tactic move = PositionAt(bot, stack, 2.0f); move.response == Response::Move)
        return move;
    if (burn)
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;
    if (IsHealer(bot))
        return HealLevel(ai, raid, active, heavy || burn, boss);
    if (heavy && bot->HealthBelowPct(65))
    {
        if (Tactic cd = CastAvailable(ai, bot, { 48707, 22812, 30823 }); cd.response == Response::Cast)
            return cd;
        if (bot->getClass() == CLASS_ROGUE)
            if (Tactic feint = CastAvailable(ai, boss, { 1966 }); feint.response == Response::Cast)
                return feint;
    }
    if (burn)
        if (Tactic burst = BurstDamage(ai, boss); burst.response == Response::Cast)
            return burst;
    return Strike(ai, boss);
}
}

bool MoveOnCinderweb(PlayerbotAI* ai, Tactic const& tactic)
{
    Player* bot = ai->GetBot();
    if (!ai->CanMove() || ai->HasStrategy("stay", ai->GetState()) || bot->GetVehicle() ||
        bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return false;

    bool drop = tactic.response == Response::Jump;
    Position const& dest = tactic.point;
    if (drop ? (bot->GetExactDist2d(Web) > 4.0f || dest.GetExactDist(Below) > 1.0f) :
        (dest.GetExactDist2d(Web) > 26.0f || std::abs(dest.GetPositionZ() - Web.GetPositionZ()) > 4.0f))
        return false;

    if (bot->IsNonMeleeSpellCast(false))
        ai->InterruptSpell();
    bot->GetMotionMaster()->Clear();
    bot->StopMoving();
    LastMovement& last = ai->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get();
    last.clear();

    // The lower floor and the web overlap in XY. A ground path can take
    // a rider straight through the web. Only descend via its centre.
    if (drop)
    {
        float height = bot->GetPositionZ() - dest.GetPositionZ();
        float duration = std::sqrt(2.0f * height / Movement::gravity);
        bot->GetMotionMaster()->MoveJumpWithGravity(dest, bot->GetExactDist(dest) / duration, Movement::gravity);
    }
    else
    {
        last.Set(bot->GetMapId(), dest.GetPositionX(), dest.GetPositionY(), dest.GetPositionZ(),
            0.0f, 0.0f, MovementPriority::MOVEMENT_FORCED);
        bot->GetMotionMaster()->MovePoint(0, dest, false);
    }
    return true;
}

bool BlockBethtilacAction(Player* bot, Action* action, Tactic const& tactic)
{
    auto* cast = dynamic_cast<CastSpellAction*>(action);
    if (!cast)
        return false;

    std::string const spell = cast->getSpell();
    if (IsTank(bot) && (spell == "battle stance" || spell == "berserker stance" || spell == "cat form" ||
        spell == "unholy presence" || spell == "frost presence"))
        return true;
    if (tactic.response == Response::SpellClick)
        return true;

    Creature* boss = bot->GetInstanceScript()->GetCreature(Bethtilac);
    return boss && (boss->HasReactState(REACT_PASSIVE) || boss->HealthAbovePct(30)) &&
        (spell == "rapid fire" || spell == "arcane power" || spell == "icy veins" || spell == "adrenaline rush" ||
         spell == "recklessness" || spell == "avenging wrath");
}

Tactic HandleBethtilac(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!instance || bot->GetMapId() != 720 || bot->GetMap()->IsHeroic() || instance->GetBossState(Bethtilac) != IN_PROGRESS ||
        !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) || ai->HasStrategy("stay", ai->GetState()) ||
        bot->GetExactDist2d(Rally) > 70.0f)
        return {};

    Creature* boss = instance->GetCreature(Bethtilac);
    auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
    if (!boss || !boss->IsAlive() || !trigger)
        return {};
    if (bot->GetVehicle() || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    BethtilacPull& pull = trigger->GetBethtilacPull();
    if (pull.instance != bot->GetInstanceId() || pull.boss != boss->GetGUID())
    {
        pull = {};
        pull.instance = bot->GetInstanceId();
        pull.boss = boss->GetGUID();
    }

    Raid raid(bot);
    bool final = !Upstairs(boss) && boss->HasReactState(REACT_AGGRESSIVE);
    auto now = GameTime::GetGameTimeSteadyPoint();
    bool leech = boss->HasAura(LeechVenom);
    int32 energy = boss->GetPower(POWER_ENERGY);
    bool casting = Casting(boss) == Devastation;
    if (casting)
        pull.resume = now + std::chrono::seconds(6);

    bool leave = final || casting || energy <= (leech ? 8 : 4) || now < pull.resume;
    if (!leave)
        pull.warned = false;
    else if (!pull.warned && !final && (bot == raid.main ||
        (bot == raid.off && raid.main && !raid.main->GetSession()->IsBot())))
    {
        pull.warned = true;
        ai->TellMasterNoFacing("Smoldering Devastation! Drop through the centre of the web.");
    }

    if (Upstairs(bot))
        return OnWeb(ai, raid, boss, leave);

    // The spell refills her energy before she starts her final descent.
    // Allow time to ride, reach the centre and get off the web again.
    bool climb = !leave && Upstairs(boss) && energy > (leech ? 32 : 16);
    Player* rider = climb ? raid.NextRider() : nullptr;
    if (bot == rider)
        if (Tactic board = Board(bot); board.response != Response::None)
            return board;

    Ground floor(bot, raid, boss, final);
    if (final)
        return FinalPhase(ai, raid, floor, boss, pull);
    return FloorTeam(ai, raid, floor, rider || energy < 35);
}
}
