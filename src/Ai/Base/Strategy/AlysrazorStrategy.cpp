/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "Creature.h"
#include "CreatureAI.h"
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
#include "Spell.h"
#include "WorldSession.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>


namespace CataclysmDungeons
{
namespace
{
enum Encounter : uint32
{
    Alysrazor       = 3,
    VortexTimer     = 2, // boss_alysrazor::GetData, milliseconds
    Feather         = 53089,
    FeatherBar      = 101410,
    Launch          = 98624,
    Wings           = 98619,
    PowerRing       = 53554,
    Cloud           = 53541,
    EastInitiate    = 53896,
    WestInitiate    = 53369,
    Fieroblast      = 101223,
    Brushfire       = 53372,
    CastBrushfire   = 98868,
    Imprinted       = 99389,
    FirstEgg        = 53681,
    SecondEgg       = 53899,
    FirstHatchling  = 53509,
    SecondHatchling = 53898,
    Worm            = 53520,
    Hungry          = 99361,
    Tantrum         = 99362,
    Vortex          = 53693,
    Burnout         = 99432,
    Spark           = 99921,
    Ignited         = 99922,
    Clawshaper      = 53734,
    Ignition        = 99919,
    BlazingClaw     = 99844
};

Position const Center = { -41.40f, -271.26f, 54.69f };
Position const FlightCenter = { -37.66f, -279.5f, 130.23f };
Position const Eggs[] = { { -46.96f, -266.20f, 55.04f }, { -33.06f, -287.83f, 53.90f } };
Position const Landings[] = {
    { -23.79f, -323.36f, 52.92f }, { 3.31f, -270.27f, 54.10f },
    { -58.88f, -233.64f, 55.44f }, { -87.22f, -287.45f, 55.25f }
};

Position Offset(Position const& from, float angle, float distance)
{
    return { from.GetPositionX() + distance * std::cos(angle), from.GetPositionY() + distance * std::sin(angle),
        from.GetPositionZ() };
}

std::vector<Creature*> Nearby(Player* bot, uint32 entry, float radius = 140.0f)
{
    std::vector<Creature*> result;
    bot->GetCreatureListWithEntryInGrid(result, entry, radius);
    std::erase_if(result, [](Creature* unit) { return !unit->IsAlive(); });
    return result;
}

struct Raid
{
    std::vector<Player*> members;
    Player* main = nullptr;
    Player* off = nullptr;
    unsigned lane = 0;
    bool flyer = false;
    bool collecting = false;
    bool protectedRaid = false;
    bool ranged;

    explicit Raid(Player* bot) : ranged(!IsTank(bot) && PlayerbotAI::IsRanged(bot, true))
    {
        std::vector<Player*> shooters;
        unsigned melee = 0;
        unsigned healers = 0;
        for (Group::MemberSlot const& slot : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(slot.guid);
            if (!player || !player->IsAlive() || player->IsBeingTeleported() || player->GetExactDist2d(Center) > 95.0f)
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
            else if (player->GetSession()->IsBot())
            {
                if (IsHealer(player))
                {
                    if (player == bot)
                        lane = healers;
                    ++healers;
                }
                else if (PlayerbotAI::IsRanged(player, true))
                    shooters.push_back(player);
                else
                {
                    if (player == bot)
                        lane = melee;
                    ++melee;
                }
            }
        }

        // Keep at least one damage dealer on each ground assignment. Prefer
        // mages for the air team. Never count on a human picking up feathers.
        std::stable_partition(shooters.begin(), shooters.end(), [](Player* p) { return p->getClass() == CLASS_MAGE; });
        bool large = bot->GetMap()->Is25ManRaid();
        unsigned damage = shooters.size() + melee;
        unsigned air = damage > 2 ? std::min(large ? 3u : 1u, damage - 2) : 0;
        for (unsigned i = 0; i < shooters.size(); ++i)
        {
            Player* player = shooters[i];
            if (i < air)
            {
                flyer |= player == bot;
                collecting |= !player->HasAura(Wings) && !player->HasAura(Launch);
            }
            else if (player == bot)
                lane = i - air + melee;
        }

        // Once the hatchlings die, each tank helps the team nearest its egg.
        lane = bot == main ? 2 : bot == off ? 0 : (lane % 2) * 2;
    }
};

Tactic Strike(PlayerbotAI* ai, Creature* target)
{
    Player* bot = ai->GetBot();
    if (bot->GetVictim() == target)
    {
        if (bot->HasAura(Wings))
        {
            // Short casts and instant DoTs fit between successive rings.
            if (bot->getClass() == CLASS_MAGE)
            {
                if (bot->HasAura(48108))
                    if (Tactic pyro = CastAvailable(ai, target, { 92315 }); pyro.response == Response::Cast)
                        return pyro;
                if (!target->HasAura(44457, bot->GetGUID()))
                    if (Tactic bomb = CastAvailable(ai, target, { 44457 }); bomb.response == Response::Cast)
                        return bomb;
                if (bot->HasAura(100029))
                    if (Tactic hot = CastAvailable(ai, target, { 11129, 133 }); hot.response == Response::Cast)
                        return hot;
                if (Tactic fire = CastAvailable(ai, target, { 2136, 2948, 133 }); fire.response == Response::Cast)
                    return fire;
            }
        }
        if (bot->getClass() == CLASS_HUNTER && !target->HasAura(1978, bot->GetGUID()))
            if (Tactic sting = CastAvailable(ai, target, { 1978 }); sting.response == Response::Cast)
                return sting;
        if (bot->getClass() == CLASS_WARLOCK && !target->HasAura(172, bot->GetGUID()))
            if (Tactic dot = CastAvailable(ai, target, { 172 }); dot.response == Response::Cast)
                return dot;
        if (Tactic hit = DirectDamage(ai, target); hit.response == Response::Cast)
            return hit;
        if (bot->getClass() == CLASS_MAGE)
            if (Tactic fire = CastAvailable(ai, target, { 133, 2948, 2136 }); fire.response == Response::Cast)
                return fire;
    }
    return Tactic::Focus(target);
}

Tactic Disrupt(PlayerbotAI* ai, Creature* caster)
{
    Tactic kick = Interrupt(ai, caster);
    if (kick.response == Response::None)
        kick = CastAvailable(ai, caster, { 853, 408, 5211, 49576 });
    if (kick.response == Response::Cast)
        kick.interruptCast = true;
    return kick;
}

Tactic Heal(PlayerbotAI* ai, Raid const& raid, bool heavy)
{
    Player* bot = ai->GetBot();
    Player* lowest = nullptr;
    unsigned injured = 0;
    for (Player* player : raid.members)
    {
        if (!player->HealthBelowPct(93) || !bot->IsWithinDistInMap(player, 39.0f) || !bot->IsWithinLOSInMap(player))
            continue;
        if (!lowest || player->GetHealthPct() < lowest->GetHealthPct())
            lowest = player;
        if (player->HealthBelowPct(80))
            ++injured;
        if (IsTank(player) && player->HealthBelowPct(65))
            if (Tactic heal = HealFocusedTarget(ai, player, true); heal.response == Response::Cast)
                return heal;
    }

    if (injured >= 3)
    {
        if (heavy && !raid.protectedRaid)
            if (Tactic cd = CastAvailable(ai, bot, { 740, 64843, 98008, 31821 }); cd.response == Response::Cast)
                return cd;
        if (Tactic aoe = CastAvailable(ai, lowest, { 48438, 1064, 596, 82327 }); aoe.response == Response::Cast)
            return aoe;
    }
    if (lowest)
        if (Tactic heal = HealFocusedTarget(ai, lowest, heavy); heal.response == Response::Cast)
            return heal;
    return Tactic::Hold();
}

Tactic Collect(Player* bot, float range)
{
    if (!bot->HasAura(FeatherBar) || bot->GetPower(POWER_ALTERNATE_POWER) >= 3)
        return {};

    Creature* closest = nullptr;
    for (Creature* feather : Nearby(bot, Feather, range))
        if (feather->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) &&
            (!closest || bot->GetExactDist(feather) < bot->GetExactDist(closest)))
            closest = feather;

    if (!closest)
        return {};
    if (bot->GetExactDist(closest) < 4.0f)
        return Tactic::SpellClick(closest);
    return TakeCover(bot, *closest, 1.0f);
}

// Incendiary Clouds are scattered above and below the flight path. Check
// the whole segment, since a safe ring can be on the far side of a cloud.
bool CloudOnPath(Position const& from, Position const& to, Creature* cloud)
{
    float x = to.GetPositionX() - from.GetPositionX();
    float y = to.GetPositionY() - from.GetPositionY();
    float z = to.GetPositionZ() - from.GetPositionZ();
    float dot = x * (cloud->GetPositionX() - from.GetPositionX()) +
        y * (cloud->GetPositionY() - from.GetPositionY()) + z * (cloud->GetPositionZ() - from.GetPositionZ());
    float length = x * x + y * y + z * z;
    float t = length > 0.0f ? std::clamp(dot / length, 0.0f, 1.0f) : 0.0f;
    return cloud->GetExactDist(from.GetPositionX() + t * x, from.GetPositionY() + t * y,
        from.GetPositionZ() + t * z) < 8.0f;
}

Tactic Fly(Position const& dest, bool urgent = false)
{
    return { Response::RideWind, dest, {}, 0, urgent };
}

Tactic Chase(PlayerbotAI* ai, Creature* boss, AlysrazorPull& pull)
{
    Player* bot = ai->GetBot();
    auto clouds = Nearby(bot, Cloud);
    Creature* ring = nullptr;
    for (Creature* orb : Nearby(bot, PowerRing))
    {
        if ((!pull.ring.IsEmpty() && orb->GetGUID().GetCounter() <= pull.ring.GetCounter()) ||
            std::ranges::any_of(clouds, [orb](Creature* cloud) { return orb->GetExactDist(cloud) < 8.0f; }))
            continue;
        if (!ring || orb->GetGUID().GetCounter() > ring->GetGUID().GetCounter())
            ring = orb;
    }

    // Work along the inside of the circle between spawns. Leave time to
    // attack while waiting for the next ring instead of chasing every tick.
    Position target = Offset(FlightCenter, FlightCenter.GetAngle(boss) - 0.15f, 37.0f);
    if (ring)
    {
        target = ring->GetPosition();
        if (bot->GetExactDist(ring) < 3.0f)
            pull.ring = ring->GetGUID();
    }
    if (bot->GetExactDist(target) > (ring ? 3.0f : 32.0f))
    {
        Creature* obstacle = nullptr;
        for (Creature* cloud : clouds)
            if (CloudOnPath(*bot, target, cloud) && (!obstacle || bot->GetExactDist(cloud) < bot->GetExactDist(obstacle)))
                obstacle = cloud;
        if (obstacle)
        {
            Position detour = Offset(*obstacle, obstacle->GetAngle(FlightCenter), 13.0f);
            detour.m_positionZ = FlightCenter.GetPositionZ();
            if (bot->GetExactDist(detour) > 3.0f)
                return Fly(detour, true);
        }
        return Fly(target, ring != nullptr);
    }
    return Strike(ai, boss);
}

// The outer tornadoes turn at radius 40. Leave room for their damage
// radius and combat reach, but stay inside the 60-yard Harsh Winds check.
Position Shelter(Player* bot)
{
    int start = int(std::round(Center.GetAngle(bot) * 8.0f / float(M_PI)));
    for (int offset : { 0, 1, -1, 2, -2 })
    {
        Position point = Offset(Center, float(start + offset) * float(M_PI) / 8.0f, 55.5f);
        float z = bot->GetMapHeight(point.GetPositionX(), point.GetPositionY(), 68.0f, true, 25.0f);
        if (std::abs(z - Center.GetPositionZ()) < 4.0f)
        {
            point.m_positionZ = z;
            return point;
        }
    }
    return { 13.0f, -271.26f, 53.6f };
}

Tactic Tornadoes(PlayerbotAI* ai, Raid const& raid, Position const& shelter)
{
    Player* bot = ai->GetBot();
    if (Tactic move = TakeCover(bot, shelter, 1.5f); move.response == Response::Move)
        return move;
    if (IsHealer(bot))
        return Heal(ai, raid, false);

    // A late Initiate can survive the last wave. Finish it only from
    // shelter, without following it across an active tornado lane.
    Creature* target = nullptr;
    for (uint32 entry : { EastInitiate, WestInitiate })
        for (Creature* add : Nearby(bot, entry, 34.0f))
        {
            if (!bot->IsValidAttackTarget(add) || !bot->IsWithinLOSInMap(add))
                continue;
            if (Casting(add) == Fieroblast)
                if (Tactic kick = Disrupt(ai, add); kick.response == Response::Cast)
                    return kick;
            if ((raid.ranged || bot->IsWithinMeleeRange(add)) && (!target || add->GetHealthPct() < target->GetHealthPct()))
                target = add;
        }
    if (target)
        return Strike(ai, target);
    return { Response::PauseDamage, {}, {} };
}

Tactic AvoidFire(Player* bot, std::vector<Creature*> const& worms, Creature* feeding = nullptr)
{
    std::vector<Hazard> hazards;
    for (Creature* fire : Nearby(bot, Brushfire, 16.0f))
    {
        hazards.push_back({ *fire, 6.0f });
        hazards.push_back({ Offset(*fire, fire->GetOrientation(), 4.0f), 5.0f });
    }

    // Spew turns counterclockwise every half second. Account for the
    // next two facings so a caster has time to leave the cone.
    for (Creature* worm : worms)
        if (worm != feeding && bot->GetExactDist2d(worm) < 23.0f)
            for (float distance : { 4.0f, 10.0f, 16.0f })
                hazards.push_back({ Offset(*worm, worm->GetOrientation() + 0.29f, distance), 3.0f + distance * 0.34f });

    if (!hazards.empty())
        if (Tactic step = Avoid(bot, hazards, &Center, 58.0f, 6.0f); step.response == Response::Move)
            return Tactic::Dodge(step.point);
    return {};
}

Tactic Feed(PlayerbotAI* ai, Creature* bird, std::vector<Creature*> const& worms)
{
    Player* bot = ai->GetBot();
    bool tantrum = bird->HasAura(Tantrum);
    if (tantrum || bot->HealthBelowPct(60))
        if (Tactic cd = TankCooldown(ai, tantrum); cd.response == Response::Cast)
            return cd;

    Creature* food = nullptr;
    if (tantrum || bird->HasAura(Hungry))
        for (Creature* worm : worms)
            if (!food || bird->GetExactDist2d(worm) < bird->GetExactDist2d(food))
                food = worm;

    if (Tactic dodge = AvoidFire(bot, worms, food); dodge.response == Response::Move)
        return dodge;
    if (food)
    {
        // Pull the hatchling across the worm. Stand on its far side out
        // of the rotating jet, so melee reach cannot leave it short.
        float angle = bird->GetAngle(food);
        if (std::cos(angle - food->GetOrientation() - 0.5f) > 0.6f)
            angle = food->GetOrientation() - 0.8f;
        if (Tactic move = TakeCover(bot, Offset(*food, angle, 5.0f), 1.5f); move.response == Response::Move)
            return move;
    }
    return Strike(ai, bird);
}

Tactic GroundTeam(PlayerbotAI* ai, Raid const& raid, Creature* boss, bool opening, bool waitForEggs, bool timeForFlight)
{
    Player* bot = ai->GetBot();
    bool tank = bot == raid.main || bot == raid.off;
    bool healer = IsHealer(bot);
    unsigned side = bot == raid.off ? 1 : 0;
    // The opening claw travels down the middle. Stack on one flank until
    // she passes, then split towards the egg and Initiate landing points.
    if (opening)
    {
        if (Tactic stack = TakeCover(bot, { -17.0f, -265.0f, 54.0f }, 3.0f); stack.response == Response::Move)
            return stack;
        return healer ? Heal(ai, raid, true) : Tactic::Hold();
    }

    if (tank)
        for (Creature* egg : Nearby(bot, side ? SecondEgg : FirstEgg))
            if (egg->GetPositionZ() < 61.0f)
            {
                if (Tactic move = TakeCover(bot, *egg, 0.7f); move.response == Response::Move)
                    return move;
                return Tactic::Hold();
            }

    auto worms = Nearby(bot, Worm);
    // Imprint is a fixate. Follow the actual victim, including a damage
    // dealer if the assigned tank died or missed their egg.
    Creature* help = nullptr;
    for (uint32 entry : { FirstHatchling, SecondHatchling })
        for (Creature* bird : Nearby(bot, entry))
        {
            if (bird->GetVictim() == bot)
                return Feed(ai, bird, worms);
            if (bird->GetVictim() && (!help || bot->GetExactDist2d(bird) < bot->GetExactDist2d(help)))
                help = bird;
        }

    if (Tactic dodge = AvoidFire(bot, worms); dodge.response == Response::Move)
        return dodge;
    if (raid.flyer && timeForFlight)
        if (Tactic pickup = Collect(bot, 125.0f); pickup.response != Response::None)
            return pickup;

    Creature* target = nullptr;
    float best = 1000.0f;
    for (uint32 entry : { EastInitiate, WestInitiate })
        for (Creature* add : Nearby(bot, entry))
        {
            if (add->GetPositionZ() > 61.0f || !bot->IsValidAttackTarget(add))
                continue;
            float score = bot->GetExactDist2d(add) * 0.20f + add->GetHealthPct();
            if ((entry == EastInitiate) != (raid.lane == 0))
                score += 150.0f;
            if (score < best)
            {
                target = add;
                best = score;
            }
        }

    if (target && Casting(target) == CastBrushfire)
    {
        // Move perpendicular to the cast line just before impact. Don't
        // chase a turning caster or pull the healers into melee.
        Spell* cast = target->GetCurrentSpell(CURRENT_GENERIC_SPELL);
        float distance = bot->GetExactDist2d(target);
        float angle = target->GetRelativeAngle(bot);
        if (cast && cast->GetRemainingCastTime() <= 1250 && distance < 40.0f &&
            std::cos(angle) > 0.0f && std::abs(std::sin(angle) * distance) < 5.5f)
        {
            float sideAngle = target->GetOrientation() + (std::sin(angle) < 0.0f ? -1.57f : 1.57f);
            Position safe = distance < 6.0f ? Offset(*target, sideAngle, 4.0f) : Offset(*bot, sideAngle, 6.5f);
            if (Tactic move = TakeCover(bot, safe); move.response == Response::Move)
                return move;
        }
    }
    if (target && Casting(target) == Fieroblast)
        if (Tactic kick = Disrupt(ai, target); kick.response == Response::Cast)
            return kick;

    if (healer)
    {
        if (Tactic heal = Heal(ai, raid, false); heal.response == Response::Cast)
            return heal;
        if (!raid.collecting && !bot->GetPower(POWER_ALTERNATE_POWER))
            if (Tactic pickup = Collect(bot, 16.0f); pickup.response != Response::None)
                return pickup;
        Position standby = Offset(Center, raid.lane ? 3.65f : 0.22f, 17.0f);
        if (target)
            standby = Offset(*target, target->GetAngle(Center), 23.0f);
        if (!target || bot->GetExactDist2d(target) > 32.0f || bot->GetExactDist2d(target) < 10.0f ||
            bot->GetExactDist2d(Center) > 36.0f)
            if (Tactic move = PositionAt(bot, standby, 6.0f); move.response == Response::Move)
                return move;
        if (target && bot->GetPower(POWER_MANA) > bot->GetMaxPower(POWER_MANA) * 3 / 4)
            if (Tactic hit = CastAvailable(ai, target, { 585, 403, 5176, 879 }); hit.response == Response::Cast)
                return hit;
        return Tactic::Hold();
    }

    if (tank && !help && waitForEggs)
    {
        if (Tactic move = PositionAt(bot, Eggs[side]); move.response == Response::Move)
            return move;
        return Tactic::Hold();
    }

    if (!target && help)
        target = help;
    if (target)
    {
        bool ranged = raid.ranged;
        if (ranged ? bot->GetExactDist2d(target) > 31.0f : !bot->IsWithinMeleeRange(target))
        {
            Position near = Offset(*target, target->GetAngle(bot), ranged ? 23.0f : 2.5f);
            if (Tactic move = PositionAt(bot, near, 0.8f); move.response == Response::Move)
                return move;
        }
        return Strike(ai, target);
    }

    if (!raid.collecting && !bot->GetPower(POWER_ALTERNATE_POWER))
        if (Tactic pickup = Collect(bot, 14.0f); pickup.response != Response::None)
            return pickup;
    if (Tactic move = PositionAt(bot, Offset(Center, Center.GetAngle(Landings[raid.lane]), 29.0f), 5.0f);
        move.response == Response::Move)
        return move;
    if (boss->GetPositionZ() < 76.0f && bot->IsValidAttackTarget(boss))
        return Strike(ai, boss);
    return { Response::PauseDamage, {}, {} };
}

Tactic Grounded(PlayerbotAI* ai, Raid const& raid, Creature* boss, AlysrazorPull& pull, bool awake)
{
    Player* bot = ai->GetBot();
    bool main = raid.main == bot;
    bool tank = main || raid.off == bot;
    int32 power = boss->GetPower(POWER_MANA);
    if (!awake)
    {
        // Clawshapers land ten yards either side of the boss. Keep both
        // in interrupt range and spend damage globals on Burnout.
        for (Creature* add : Nearby(bot, Clawshaper, 45.0f))
            if (Casting(add) == Ignition)
                if (Tactic kick = Disrupt(ai, add); kick.response == Response::Cast)
                    return kick;

        if (bot->GetExactDist2d(Center) < 17.0f && power >= 5)
            if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
                return haste;
    }

    Unit* victim = boss->GetVictim();
    auto stacks = [](Unit* unit) -> int
    {
        Aura* claw = unit ? EncounterAura(unit, BlazingClaw) : nullptr;
        return claw ? claw->GetStackAmount() : 0;
    };
    if (awake && raid.off && (victim == raid.off || stacks(raid.main) >= 8 || power >= 75))
        pull.swapped = true;

    // The tanks face her away from the stack and stand outside one
    // another's frontal. The incoming tank takes over halfway to Full Power.
    Player* active = pull.swapped && raid.off ? raid.off : raid.main;
    bool prepare = awake || power >= 40;
    Position spot = Offset(Center, float(M_PI), 10.0f);
    if (tank)
        spot = Offset(Center, prepare ? (main ? 0.97f : -0.97f) : (main ? 0.0f : float(M_PI)), 10.0f);
    if (Tactic move = TakeCover(bot, spot, 2.5f); move.response == Response::Move)
        return move;

    if (tank && prepare)
    {
        if (bot == active && awake && victim != bot)
            if (Tactic taunt = CastAvailable(ai, boss, { 355, 62124, 56222, 6795 }); taunt.response == Response::Cast)
                return taunt;
        if (awake && victim == bot)
            if (Tactic cd = TankCooldown(ai, stacks(bot) >= 5 || bot->HealthBelowPct(65)); cd.response == Response::Cast)
                return cd;
        if (bot != active)
            return { Response::PauseDamage, {}, {} };
    }
    // A taunt only matches the former leader's threat. Let the new tank
    // build a lead before continuing a high-haste burn in melee range.
    if (awake && !tank && !IsHealer(bot) && active)
    {
        auto const& threat = boss->GetThreatManager();
        if (victim == bot || threat.GetThreat(bot) >= threat.GetThreat(active) * 0.90f)
        {
            if (Tactic drop = CastAvailable(ai, bot, { 55342, 586, 1966, 29858, 66 }); drop.response == Response::Cast)
                return drop;
            return { Response::PauseDamage, {}, {} };
        }
    }
    if (awake && power >= 80 && !raid.protectedRaid)
        if (Tactic cd = CastAvailable(ai, bot, { 97462, 70940 }); cd.response == Response::Cast)
            return cd;
    if (IsHealer(bot))
    {
        Tactic heal = Heal(ai, raid, awake);
        if (heal.response == Response::Cast || awake)
            return heal;
        if (Tactic hit = CastAvailable(ai, boss, { 585, 403, 5176, 879 }); hit.response == Response::Cast)
            return hit;
        return Tactic::Hold();
    }

    if (!awake && !tank)
        if (Tactic burst = BurstDamage(ai, boss); burst.response == Response::Cast)
            return burst;
    return Strike(ai, boss);
}
}

// Fieroblast gets faster with each completed cast. Respond during the
// normal AI delay, including while finishing a long heal or damage spell.
bool CheckAlysrazorInterrupt(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!instance || instance->GetBossState(Alysrazor) != IN_PROGRESS || bot->GetMap()->IsHeroic() ||
        !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) || !bot->IsAlive() || bot->GetVehicle() ||
        bot->HasUnitState(UNIT_STATE_LOST_CONTROL) || bot->GetPositionZ() > 63.0f || bot->HasAura(Wings) ||
        ai->HasStrategy("stay", ai->GetState()) || bot->GetExactDist2d(Center) > 95.0f)
        return false;

    Creature* boss = instance->GetCreature(Alysrazor);
    if (!boss || boss->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE) || boss->HasAura(Ignited))
        return false;
    bool burn = boss->HasAura(Burnout);
    if (!burn && (boss->AI()->GetData(VortexTimer) < 11000 || bot->HasAura(Imprinted)))
        return false;

    auto attempt = [&](Creature* add)
    {
        if (Casting(add) != uint32(burn ? Ignition : Fieroblast))
            return false;
        Tactic kick = Disrupt(ai, add);
        if (kick.response != Response::Cast)
            return false;
        if (bot->IsNonMeleeSpellCast(false, false, true))
            ai->InterruptSpell();
        if (!bot->HasInArc(float(M_PI), add))
            bot->SetOrientation(bot->GetAngle(add));
        return ai->CastSpell(kick.spellId, add);
    };

    if (burn)
    {
        for (Creature* add : Nearby(bot, Clawshaper, 41.0f))
            if (attempt(add))
                return true;
    }
    else
    {
        if (Unit* target = bot->GetVictim(); target && (target->GetEntry() == EastInitiate || target->GetEntry() == WestInitiate))
            if (Creature* add = target->ToCreature(); add && attempt(add))
                return true;
        for (uint32 entry : { EastInitiate, WestInitiate })
            for (Creature* add : Nearby(bot, entry, 41.0f))
                if (add != bot->GetVictim() && attempt(add))
                    return true;
    }
    return false;
}

bool BlockAlysrazorAction(Player* bot, Action* action)
{
    auto* cast = dynamic_cast<CastSpellAction*>(action);
    if (!cast)
        return false;
    std::string const spell = cast->getSpell();
    if (IsTank(bot) && (spell == "battle stance" || spell == "berserker stance" || spell == "cat form" ||
        spell == "unholy presence" || spell == "frost presence"))
        return true;

    Creature* boss = bot->GetInstanceScript()->GetCreature(Alysrazor);
    return boss && !boss->HasAura(Burnout) && !IsTank(bot) && boss->AI()->GetData(VortexTimer) < 150000 &&
        (spell == "rapid fire" || spell == "arcane power" || spell == "icy veins" || spell == "adrenaline rush" ||
         spell == "recklessness" || spell == "avenging wrath");
}

bool FlyWithAlysrazor(PlayerbotAI* ai, Position const& destination)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || bot->GetMapId() != 720 || bot->GetMap()->IsHeroic() || instance->GetBossState(Alysrazor) != IN_PROGRESS ||
        !bot->HasAura(Wings) || !bot->IsAlive() || !ai->CanMove() || bot->GetVehicle() ||
        ai->HasStrategy("stay", ai->GetState()) || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE ||
        destination.GetExactDist2d(Center) > 85.0f || destination.GetPositionZ() < 47.0f || destination.GetPositionZ() > 150.0f)
        return false;

    float x, y, z;
    if (bot->GetMotionMaster()->GetDestination(x, y, z) && destination.GetExactDist(x, y, z) < 1.0f)
        return true;
    if (bot->IsNonMeleeSpellCast(false))
        ai->InterruptSpell();
    bot->GetMotionMaster()->Clear();
    bot->StopMoving();
    ai->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get().clear();
    bot->AddUnitMovementFlag(MOVEMENTFLAG_FLYING);
    bot->GetMotionMaster()->MovePoint(0, destination, false, bot->GetSpeed(MOVE_FLIGHT));
    return true;
}

Tactic HandleAlysrazor(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!instance || bot->GetMapId() != 720 || bot->GetMap()->IsHeroic() || instance->GetBossState(Alysrazor) != IN_PROGRESS ||
        !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) || ai->HasStrategy("stay", ai->GetState()) ||
        bot->GetExactDist2d(Center) > 95.0f)
        return {};

    Creature* boss = instance->GetCreature(Alysrazor);
    auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
    if (!boss || !boss->IsAlive() || !trigger)
        return {};
    if (bot->GetVehicle() || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    AlysrazorPull& pull = trigger->GetAlysrazorPull();
    auto now = GameTime::GetGameTimeSteadyPoint();
    if (pull.instance != bot->GetInstanceId() || pull.boss != boss->GetGUID())
    {
        pull = {};
        pull.instance = bot->GetInstanceId();
        pull.boss = boss->GetGUID();
        pull.vortex = now + std::chrono::seconds(196);
    }

    Raid raid(bot);
    bool awake = boss->HasAura(Ignited) || boss->HasReactState(REACT_AGGRESSIVE);
    if (awake || boss->HasAura(Burnout) || boss->HasAura(Spark))
    {
        pull.grounded = true;
        return Grounded(ai, raid, boss, pull, awake);
    }

    if (pull.grounded)
    {
        pull.grounded = pull.swapped = pull.landing = false;
        pull.ring.Clear();
        pull.shelter = {};
        pull.vortex = now + std::chrono::seconds(179);
    }

    // Resynchronise on late joins and subsequent flights. Keep the normal
    // schedule as a fallback for servers without the event timer query.
    uint32 remaining = boss->AI()->GetData(VortexTimer);
    if (remaining && remaining <= 196000)
        pull.vortex = now + std::chrono::milliseconds(remaining);
    auto left = pull.vortex - now;
    bool tornado = left <= std::chrono::seconds(10) || boss->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE) ||
        bot->FindNearestCreature(Vortex, 115.0f);

    if (tornado && !pull.shelter.GetPositionZ())
        pull.shelter = Shelter(bot);
    if (bot->HasAura(Launch))
        return Tactic::Hold();
    if (Aura* wings = bot->GetAura(Wings))
    {
        if (tornado || wings->GetDuration() < 7500)
            pull.landing = true;
        if (!pull.landing)
            return Chase(ai, boss, pull);
        Position land = tornado ? pull.shelter : Shelter(bot);
        if (bot->GetExactDist(land) > 1.0f)
            return Fly(land, true);
        return Tactic::Hold();
    }
    pull.landing = false;
    if (tornado)
        return Tornadoes(ai, raid, pull.shelter);
    return GroundTeam(ai, raid, boss, left > std::chrono::seconds(174) && boss->GetPositionZ() < 86.0f,
        left > std::chrono::seconds(146), left > std::chrono::seconds(32));
}
}
