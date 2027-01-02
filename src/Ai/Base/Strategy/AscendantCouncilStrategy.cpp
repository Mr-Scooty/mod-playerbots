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
#include "ThreatManager.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
enum Council : uint32
{
    Encounter      = 2,
    Ignacious      = 8,
    Feludius       = 9,
    Terrastra      = 10,
    Arion          = 11,
    Monstrosity    = 12,

    WaterBomb      = 44201,
    FireTrail      = 47501,
    Cyclone        = 44747,
    GravityWell    = 44824,
    Eruption       = 44845,
    Plume          = 45420,
    LiquidIce      = 45452,
    CrushVehicle   = 45476,

    Aegis          = 82631,
    RisingFlames   = 82636,
    FlameTorrent   = 82777,
    BurningBlood   = 82660,
    FlameImbued    = 82663,
    InfernoRush    = 88579,
    HeartOfIce     = 82665,
    FrostImbued    = 82666,
    HydroLance     = 82752,
    WaterBombCast  = 82699,
    Waterlogged    = 82762,
    Glaciate       = 82746,
    Frozen         = 82772,
    SwirlingWinds  = 83500,
    Grounded       = 83581,
    Spikes         = 83662,
    HardenSkin     = 83718,
    LightningRod   = 83099,
    LightningBlast = 83070,
    Quake          = 83565,
    Thundershock   = 83067,
    Stasis         = 82285,
    LavaSeed       = 84911,
    GravityCrush   = 84948
};

constexpr float Pi = float(M_PI);
Position const Center = { -1008.65f, -582.72f, 831.90f };

Position Offset(Position const& origin, float angle, float distance)
{
    return { origin.GetPositionX() + distance * std::cos(angle), origin.GetPositionY() + distance * std::sin(angle),
        Center.GetPositionZ() };
}

bool Active(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Group* group = bot->GetGroup();
    return bot->IsAlive() && bot->GetMapId() == 671 && !bot->GetMap()->IsHeroic() &&
        group && group->isRaidGroup() && group->GetLfgRoles(bot->GetGUID()) &&
        bot->GetExactDist2d(Center) < 85.0f && !bot->GetVehicle() && !ai->HasStrategy("stay", ai->GetState());
}

bool Fighting(Creature* boss)
{
    return boss && boss->IsAlive() && boss->HasReactState(REACT_AGGRESSIVE) &&
        !boss->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NON_ATTACKABLE);
}

bool Crushed(Player* player)
{
    Unit* vehicle = player->GetVehicleBase();
    return (vehicle && vehicle->GetEntry() == CrushVehicle) || EncounterAura(player, GravityCrush);
}

struct Raid
{
    std::vector<Player*> players;
    std::vector<Player*> rods;
    Player* main = nullptr;
    Player* second = nullptr;
    unsigned slot = 0;
    unsigned count = 0;
    unsigned healer = 0;
    unsigned damage = 0;
    bool ranged;
    bool covered = false;

    explicit Raid(Player* bot)
    {
        auto atRange = [](Player* player)
        {
            return IsHealer(player) || (!IsTank(player) && PlayerbotAI::IsRanged(player, true));
        };
        ranged = atRange(bot);
        unsigned healers = 0, dealers = 0;
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* p = bot->GetMap()->GetPlayer(member.guid);
            if (!p || !p->IsAlive() || p->IsBeingTeleported() || p->GetExactDist2d(Center) > 85.0f)
                continue;
            players.push_back(p);
            if (p->HasAura(LightningRod))
                rods.push_back(p);
            covered |= p->HasAura(97463) || p->HasAura(70940) || p->HasAura(98007) ||
                p->HasAura(740) || p->HasAura(64843);

            if (member.roles & lfg::PLAYER_ROLE_TANK)
            {
                if (!main || (member.flags & MEMBER_FLAG_MAINTANK))
                {
                    second = main;
                    main = p;
                }
                else if (!second)
                    second = p;
                continue;
            }
            if (!p->GetSession()->IsBot())
                continue;
            if (p == bot)
            {
                healer = healers;
                damage = dealers;
                slot = count;
            }
            if (IsHealer(p))
                ++healers;
            else
                ++dealers;
            if (atRange(p) == ranged)
                ++count;
        }
        count = std::max(count, 1u);
    }
};

struct Floor
{
    std::vector<Hazard> hazards;
    std::vector<Creature*> pickups;
    bool eruption = false;

    void Scan(Player* bot, uint32 entry, float radius, uint32 aura = 0, bool collect = false)
    {
        std::vector<Creature*> effects;
        bot->GetCreatureListWithEntryInGrid(effects, entry, 115.0f);
        for (Creature* effect : effects)
        {
            if (!effect->IsAlive() || (aura && !effect->HasAura(aura)))
                continue;
            if (collect)
                pickups.push_back(effect);
            else
            {
                // Liquid Ice's radius modifier is 5% of its 99-yard
                // spell radius per unit of object scale.
                float size = entry == LiquidIce ? effect->GetObjectScale() * 4.95f + 2.0f : radius;
                hazards.push_back({ *effect, size });
            }
            if (entry == Eruption)
                eruption = true;
        }
    }

    bool Safe(Position const& point) const
    {
        return point.GetExactDist2d(Center) <= 40.0f && std::ranges::none_of(hazards,
            [&](Hazard const& h) { return point.GetExactDist2d(h.center) < h.radius; });
    }

    Position Clear(Position goal) const
    {
        if (Center.GetExactDist2d(goal) > 39.0f)
            goal = Offset(Center, Center.GetAngle(&goal), 39.0f);
        if (Safe(goal))
            return goal;
        for (float d = 3.0f; d < 65.0f; d += 3.0f)
            for (unsigned i = 0; i < 24; ++i)
            {
                Position point = Offset(goal, i * Pi / 12, d);
                if (Safe(point))
                    return point;
            }
        return goal;
    }

    Tactic Collect(Player* bot, float reach) const
    {
        Creature* nearest = nullptr;
        float best = 1000.0f;
        for (Creature* pickup : pickups)
        {
            float cost = bot->GetExactDist2d(pickup);
            if (std::ranges::any_of(hazards, [pickup](Hazard const& h)
                { return pickup->GetExactDist2d(h.center) < h.radius; }))
                cost += 18.0f;
            if (cost < best)
            {
                best = cost;
                nearest = pickup;
            }
        }
        if (!nearest)
            return {};
        // Touch the actual effect and wait for its pulse. The buff and
        // any knockback or pull are applied by the encounter itself.
        if (bot->GetExactDist2d(nearest) < reach)
            return bot->isMoving() ? Tactic{ Response::Stop, {}, {} } : Tactic::Hold();
        return TakeCover(bot, nearest->GetPosition(), 0.7f);
    }
};

Tactic PrepareCast(PlayerbotAI* ai, Creature* boss, uint32 spell)
{
    if (!Fighting(boss) || Casting(boss) != spell || (spell == RisingFlames && EncounterAura(boss, Aegis)))
        return {};
    return Interrupt(ai, boss);
}

Tactic Kick(PlayerbotAI* ai, InstanceScript* instance)
{
    for (auto [id, spell] : { std::pair{ Ignacious, RisingFlames }, { Feludius, HydroLance },
        { Terrastra, HardenSkin }, { Arion, LightningBlast } })
        if (Tactic kick = PrepareCast(ai, instance->GetCreature(id), spell); kick.response == Response::Cast)
            return kick;
    return {};
}

// The first councillor to reach 25% ends the phase. The health left on
// both pairs becomes the Monstrosity's starting health.
Creature* DamageTarget(Player* bot, Creature* first, Creature* second, Raid const& raid, bool fire)
{
    if (!second)
        return first;
    if (!Fighting(first))
        return second;
    if (!Fighting(second))
        return first;
    if (fire && (EncounterAura(first, Aegis) || Casting(first) == Aegis || Casting(first) == RisingFlames))
        return first;

    float difference = first->GetHealthPct() - second->GetHealthPct();
    if (std::abs(difference) > 4.0f || first->HealthBelowPct(30) || second->HealthBelowPct(30))
        return difference > 0 ? first : second;
    if (fire)
    {
        bool frost = bot->HasAura(FrostImbued), flame = bot->HasAura(FlameImbued);
        if (frost != flame)
            return frost ? first : second;
    }
    else if (EncounterAura(first, HardenSkin))
        return first;
    return raid.damage % 2 ? second : first;
}

Tactic Heal(PlayerbotAI* ai, Raid const& raid, bool final)
{
    Player* bot = ai->GetBot();
    std::vector<Player*> crushed;
    Player* patient = nullptr;
    unsigned hurt = 0;
    for (Player* p : raid.players)
    {
        if (!bot->IsWithinDistInMap(p, 39.0f) || !bot->IsWithinLOSInMap(p))
            continue;
        if (Crushed(p))
            crushed.push_back(p);
        hurt += p->HealthBelowPct(75);
        if (p->HealthBelowPct(IsTank(p) || final ? 94 : 84) && (!patient || p->GetHealthPct() < patient->GetHealthPct()))
            patient = p;
    }
    if (!crushed.empty())
    {
        // Split healers across the three targets in 25-player raids.
        Player* victim = crushed[raid.healer % crushed.size()];
        if (victim->HealthBelowPct(97))
        {
            if (Tactic save = CastAvailable(ai, victim, { 17, 20473, 61295, 47540, 18562 }); save.response == Response::Cast)
                return save;
            return HealFocusedTarget(ai, victim, true);
        }
    }

    if (!patient)
        return {};
    if (hurt >= 3 && patient->HealthAbovePct(40))
        if (Tactic group = CastAvailable(ai, patient, { 34861, 48438, 1064, 82327 }); group.response == Response::Cast)
            return group;
    return HealFocusedTarget(ai, patient, final || IsTank(patient) || EncounterAura(patient, Frozen));
}

Tactic Cleanse(PlayerbotAI* ai, Raid const& raid)
{
    for (Player* player : raid.players)
    {
        // Let the two-second pulses reach melee and ranged before
        // removing the growing damage. Rescue low players immediately.
        Aura* aura = player->GetAura(HeartOfIce);
        if (!aura)
            aura = player->GetAura(BurningBlood);
        if (EncounterAura(player, Frozen) ||
            (aura && (aura->GetMaxDuration() - aura->GetDuration() >= 9000 || player->HealthBelowPct(50))))
            if (Tactic dispel = DispelAlly(ai, player); dispel.response == Response::Cast)
                return dispel;
    }
    return {};
}

Position PairAnchor(Raid const& raid, Creature* first, CouncilPull const& pull, bool fire)
{
    // Follow a human tank's placement. Both bot tanks use the same
    // sidestep when Terrastra marks the ground around the melee.
    if (raid.main && !raid.main->GetSession()->IsBot() && Center.GetExactDist2d(first) < 27.0f)
        return first->GetPosition();
    if (fire)
        return Center;
    return Offset(Center, pull.step % 2 ? 0.0f : Pi, 10.0f);
}

Position Formation(Player* bot, Creature* target, Raid const& raid, Position const& anchor, Floor const& floor)
{
    if (bot == raid.main || bot == raid.second)
    {
        Position point = Offset(anchor, -Pi / 2, target->GetCombatReach() + 2.5f);
        point.m_positionX += bot == raid.main ? -2.5f : 2.5f;
        return floor.Clear(point);
    }

    float fraction = (raid.slot + 0.5f) / raid.count;
    if (raid.ranged)
    {
        // Two staggered arcs keep the frontal cone clear and leave
        // enough room between ranged players for Inferno Leap.
        float angle = (fraction - 0.5f) * 1.25f * Pi + Pi / 2;
        return floor.Clear(Offset(Center, angle, raid.count > 9 && raid.slot % 2 ? 32.0f : 19.0f));
    }
    float angle = target->GetOrientation() + Pi + (fraction - 0.5f) * 1.3f;
    Position point = Offset(*target, angle, bot->GetMeleeRange(target) - 1.8f);
    return floor.Clear(point);
}

Tactic FireAndWater(Player* bot, Creature* fire, Creature* water, Raid const& raid, Floor& floor,
    CouncilPull& pull, Position& spot, Creature*& target)
{
    auto now = GameTime::GetGameTimeSteadyPoint();
    uint32 cast = Casting(water);
    // Use the actual Water Bomb cast to re-sync after a late pull or
    // delayed cast. Glaciate is scheduled thirteen seconds later.
    if (cast == WaterBombCast)
        if (Spell* spell = water->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            pull.glaciate = now + Milliseconds(spell->GetRemainingCastTime() + 11000);
    if (cast == Glaciate)
        pull.glaciate = now + Seconds(33);
    bool prepare = now + Milliseconds(7200) >= pull.glaciate && now < pull.glaciate + Seconds(5);
    bool wet = bot->HasAura(Waterlogged);
    floor.Scan(bot, FireTrail, 5.2f, InfernoRush, wet);
    floor.Scan(bot, WaterBomb, 7.5f);

    if (wet)
        if (Tactic dry = floor.Collect(bot, 1.8f); dry.response != Response::None)
            return dry;

    if (prepare && bot == raid.second)
        return TakeCover(bot, floor.Clear(Offset(Center, Pi, 37.0f)), 1.5f);
    if (cast == Glaciate || (prepare && bot != raid.second))
    {
        if (bot != raid.main)
            target = Fighting(fire) ? fire : water;
        if (cast == Glaciate)
            floor.hazards.push_back({ *water, 20.0f });
        if (cast == Glaciate && bot == raid.second)
        {
            // Keep running toward the raid after crossing Feludius.
            // Reversing relative to the moving tank would turn it back.
            float direction = water->GetExactDist2d(Center) > 6.0f ? water->GetAngle(&Center) : 0.0f;
            Position back = Offset(*water, direction, 26.0f);
            return TakeCover(bot, floor.Clear(back), 1.0f);
        }
    }

    Position anchor = PairAnchor(raid, fire, pull, true);
    spot = Formation(bot, target, raid, anchor, floor);
    if (!prepare && cast != Glaciate && bot != raid.main && bot != raid.second)
    {
        Aura* imbue = bot->GetAura(HeartOfIce);
        if (!imbue)
            imbue = bot->GetAura(BurningBlood);
        if (imbue)
        {
            int32 elapsed = imbue->GetMaxDuration() - imbue->GetDuration();
            // Carry the imbue through the melee group, then out to
            // ranged players while there are still several pulses left.
            spot = floor.Clear(Offset(anchor, Pi / 2, elapsed < 4500 ? 4.0f : 15.0f));
        }
    }
    return {};
}

Tactic AirAndEarth(PlayerbotAI* ai, Creature* earth, Creature* air, Raid const& raid, Floor& floor,
    CouncilPull& pull, Position& spot, Creature* target)
{
    auto now = GameTime::GetGameTimeSteadyPoint();
    Player* bot = ai->GetBot();
    // Quake opens the cycle. The two protections cancel one another,
    // so keep the current one until its corresponding cast has landed.
    if (Casting(earth) == Quake || Casting(air) == Thundershock)
    {
        pull.winds = Casting(earth) == Quake;
        Creature* caster = pull.winds ? earth : air;
        if (Spell* spell = caster->GetCurrentSpell(CURRENT_GENERIC_SPELL))
            pull.ultimate = now + Milliseconds(spell->GetRemainingCastTime() + 150);
    }
    else if (now >= pull.ultimate)
    {
        pull.winds = !pull.winds;
        pull.ultimate = now + (pull.winds ? Seconds(30) : Seconds(38));
    }

    floor.Scan(bot, Eruption, 6.0f, Spikes);
    if (floor.eruption && !pull.eruption)
        ++pull.step;
    pull.eruption = floor.eruption;

    bool need = !bot->HasAura(pull.winds ? SwirlingWinds : Grounded);
    floor.Scan(bot, Cyclone, 10.0f, 0, need && pull.winds);
    floor.Scan(bot, GravityWell, 12.0f, 0, need && !pull.winds);
    for (Player* player : raid.rods)
        if (player != bot)
            floor.hazards.push_back({ *player, 13.0f });

    bool urgent = pull.ultimate <= now + Seconds(9);
    if (need && (Casting(earth) == Quake || Casting(air) == Thundershock))
    {
        // A moving cyclone or a late pull from a well can put the
        // required protection out of reach. Mitigate the hit and keep
        // trying for the buff on the next update.
        float seconds = std::chrono::duration<float>(pull.ultimate - now).count();
        float reach = 5.0f + bot->GetSpeed(MOVE_RUN) * std::max(0.0f, seconds - 0.5f);
        if (std::ranges::none_of(floor.pickups, [&](Creature* p) { return bot->GetExactDist2d(p) <= reach; }))
        {
            if (!raid.covered)
                if (Tactic cd = CastAvailable(ai, bot, { 97462, 70940 }); cd.response == Response::Cast)
                    return cd;
            if (Tactic cd = TankCooldown(ai, true); cd.response == Response::Cast)
                return cd;
            if (Tactic cd = CastAvailable(ai, bot, { 47585, 30823, 33206, 17, 1463 }); cd.response == Response::Cast)
                return cd;
        }
    }
    if (bot->HasAura(LightningRod) && !(urgent && need))
    {
        // Separate Rods from each other as well as from the main group.
        for (Player* player : raid.players)
            if (player != bot && !player->HasAura(LightningRod))
                floor.hazards.push_back({ *player, 12.0f });
        if (!floor.Safe(*bot))
        {
            // Pick the closest open sector. A carrier still missing
            // its protection should isolate on the side of the source.
            Position edge = floor.Clear(Offset(Center, Center.GetAngle(bot), 37.0f));
            float best = 1000.0f;
            for (unsigned i = 0; i < 24; ++i)
            {
                Position point = Offset(Center, i * Pi / 12, 37.0f);
                if (!floor.Safe(point))
                    continue;
                float distance = point.GetExactDist2d(bot);
                if (!floor.pickups.empty())
                {
                    float nearest = 100.0f;
                    for (Creature* source : floor.pickups)
                        nearest = std::min(nearest, point.GetExactDist2d(source));
                    distance += 0.7f * nearest;
                }
                if (distance < best)
                {
                    best = distance;
                    edge = point;
                }
            }
            if (Tactic move = TakeCover(bot, edge, 1.0f); move.response == Response::Move)
                return move;
        }
        spot = bot->GetPosition();
        if (bot->isMoving() && floor.Safe(*bot))
            return { Response::Stop, {}, {} };
        return {};
    }
    // Disperse leaves only two seconds before Lightning Blast starts.
    // Close the distance as soon as Arion reappears on the rim.
    if ((!Fighting(air) || Casting(air) == LightningBlast) && bot != raid.main &&
        (bot == raid.second || bot->HasSpell(2139) || bot->HasSpell(57994) || bot->HasSpell(34490)) &&
        (!urgent || !need))
    {
        float range = bot == raid.second ? 3.5f : bot->HasSpell(57994) ? 21.0f : 32.0f;
        if (bot->GetExactDist2d(air) > range + 1.5f || !floor.Safe(*bot))
        {
            Position intercept = Offset(*air, air->GetAngle(bot), range);
            if (Tactic move = TakeCover(bot, floor.Clear(intercept), 1.0f); move.response == Response::Move)
                return move;
        }
        // Keep casters in range until the interrupt lands, even if
        // Quake is next and they already have Swirling Winds.
        if (floor.Safe(*bot))
            return Tactic::Hold();
    }
    if (need)
        if (Tactic buff = floor.Collect(bot, 4.0f); buff.response != Response::None)
            return buff;
    spot = Formation(bot, target, raid, PairAnchor(raid, earth, pull, false), floor);
    // A well can appear under the stack just before Quake. Once
    // protected, do not run through the opposite effect to regroup.
    if (!need && floor.Safe(*bot) && (urgent || !ClearApproach(*bot, spot, floor.hazards)))
    {
        spot = bot->GetPosition();
        if (bot->isMoving())
        {
            auto end = bot->movespline->FinalDestination();
            if (!ClearApproach(*bot, { end.x, end.y, end.z }, floor.hazards))
                return { Response::Stop, {}, {} };
        }
    }
    return {};
}

Position FinalPosition(Player* bot, Creature* boss, Raid const& raid, Floor const& floor, CouncilPull& pull)
{
    if (bot == raid.main)
    {
        // Bring the first pool to the edge, then lead the boss around
        // the room one short arc at a time. Wait for it to catch up
        // after Gravity Crush before advancing another waypoint.
        float angle = pull.step * Pi / 12;
        Position spot = floor.Clear(Offset(Center, angle, 35.0f));
        if (bot->GetExactDist2d(spot) < 3.0f && bot->GetExactDist2d(boss) < bot->GetMeleeRange(boss) + 4.0f)
        {
            pull.step = (pull.step + 1) % 24;
            spot = floor.Clear(Offset(Center, pull.step * Pi / 12, 35.0f));
        }
        return spot;
    }

    float fraction = (raid.slot + 0.5f) / raid.count;
    if (raid.ranged)
    {
        float radius = raid.count > 10 && raid.slot % 2 ? 25.0f : 14.0f;
        Position point = Offset(Center, fraction * 2 * Pi, radius);
        if (boss->GetExactDist2d(point) > 32.0f + boss->GetCombatReach())
            point = Offset(*boss, boss->GetAngle(&point), 31.0f);
        return floor.Clear(point);
    }

    // Stay on the inside of the circle at maximum melee reach. Ice
    // behind a stationary boss can cover the entire melee group.
    float angle = boss->GetAngle(&Center) + (fraction - 0.5f) * Pi;
    return floor.Clear(Offset(*boss, angle, bot->GetMeleeRange(boss) - 1.3f));
}

Tactic DefendRaid(PlayerbotAI* ai, Raid const& raid, CouncilPull const& pull)
{
    if (raid.covered)
        return {};
    auto elapsed = GameTime::GetGameTimeSteadyPoint() - pull.started;
    Player* bot = ai->GetBot();
    if (elapsed < Seconds(15))
        return {};
    // Reserve the long healing channels for the later, faster pulses
    // of Electric Instability. Avoid starting one during Gravity Crush.
    if (elapsed >= Seconds(35) && IsHealer(bot) && std::ranges::none_of(raid.players, Crushed))
        if (Tactic cd = CastAvailable(ai, bot, { 740, 64843, 98008 }); cd.response == Response::Cast)
            return cd;
    return CastAvailable(ai, bot, { 97462, 70940, 31821 });
}
}

bool CheckCouncilInterrupt(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || instance->GetBossState(Encounter) != IN_PROGRESS || !Active(ai) ||
        bot->HasUnitState(UNIT_STATE_STUNNED) || bot->HasAura(Stasis))
        return false;

    Tactic kick = Kick(ai, instance);
    if (kick.response != Response::Cast)
        return false;
    Unit* boss = ai->GetUnit(kick.target);
    if (!boss)
        return false;
    if (bot->IsNonMeleeSpellCast(false, false, true))
        ai->InterruptSpell();
    if (!bot->HasInArc(Pi, boss))
        bot->SetOrientation(bot->GetAngle(boss));
    return ai->CastSpell(kick.spellId, boss);
}

bool BlockCouncilAction(Player* bot, Action* action, Tactic const& tactic)
{
    auto* cast = dynamic_cast<CastSpellAction*>(action);
    if (!cast)
        return false;
    std::string const spell = cast->getSpell();
    if (IsTank(bot) && (spell == "battle stance" || spell == "berserker stance" || spell == "cat form" ||
        spell == "unholy presence" || spell == "frost presence"))
        return true;
    if (spell == "mass dispel" || spell == "dispel magic" || spell == "cleanse" ||
        spell == "cleanse spirit" || spell == "remove corruption" || spell == "rallying cry" ||
        spell == "divine guardian" || spell == "tranquility" || spell == "divine hymn" || spell == "spirit link totem")
        return true;

    // Save interrupts for the assigned casts, including the brief
    // Harden Skin window. The encounter action bypasses this filter.
    if (spell == "kick" || spell == "pummel" || spell == "mind freeze" || spell == "rebuke" ||
        spell == "wind shear" || spell == "counterspell" || spell == "silencing shot" || spell == "skull bash")
        return true;

    if (Unit* target = cast->GetTarget())
    {
        if (target->IsCreature() && bot->IsHostileTo(target) &&
            ((tactic.response == Response::Focus && target->GetGUID() != tactic.target) ||
             target->ToCreature()->HasReactState(REACT_PASSIVE)))
            return true;
    }
    return false;
}

Tactic HandleAscendantCouncil(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || instance->GetBossState(Encounter) != IN_PROGRESS || !Active(ai))
        return {};

    auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
    if (!trigger)
        return {};

    // Feludius and Terrastra remain aggressive throughout their
    // respective phases, including Inferno Leap and Disperse.
    bool final = Fighting(instance->GetCreature(Monstrosity));
    bool fire = !final && Fighting(instance->GetCreature(Feludius));
    Creature* first = instance->GetCreature(final ? Monstrosity : fire ? Ignacious : Terrastra);
    Creature* second = final ? nullptr : instance->GetCreature(fire ? Feludius : Arion);
    if (!first || (!final && !second) || (!fire && !Fighting(first)) || bot->HasAura(Stasis))
        return { Response::PauseDamage, {}, {}, 0, true };

    CouncilPull& pull = trigger->GetCouncilPull();
    auto now = GameTime::GetGameTimeSteadyPoint();
    if (pull.boss != first->GetGUID() || pull.instance != bot->GetInstanceId())
    {
        pull = {};
        pull.boss = first->GetGUID();
        pull.instance = bot->GetInstanceId();
        pull.started = now;
        pull.glaciate = now + Seconds(30);
        pull.ultimate = now + Milliseconds(30700);
    }

    Raid raid(bot);
    bool tank = bot == raid.main || (bot == raid.second && !final);
    Creature* target = tank ? (bot == raid.main ? first : second) : DamageTarget(bot, first, second, raid, fire);

    if (Tactic kick = Kick(ai, instance); kick.response == Response::Cast)
        return kick;
    if (tank && bot->getClass() == CLASS_WARRIOR && !bot->HasAura(71))
        if (Tactic stance = CastAvailable(ai, bot, { 71 }); stance.response == Response::Cast)
            return stance;
    if (tank && Fighting(target) && target->GetVictim() != bot && !Casting(target))
        if (Tactic taunt = CastAvailable(ai, target, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;

    Floor floor;
    Position spot;
    if (fire)
    {
        if (Tactic move = FireAndWater(bot, first, second, raid, floor, pull, spot, target); move.response != Response::None)
            return move;
    }
    else if (!final)
    {
        if (Tactic move = AirAndEarth(ai, first, second, raid, floor, pull, spot, target); move.response != Response::None)
            return move;
    }
    else
    {
        floor.Scan(bot, LiquidIce, 0.0f);
        floor.Scan(bot, Plume, 6.0f, LavaSeed);
        spot = FinalPosition(bot, first, raid, floor, pull);
    }

    if (!floor.Safe(*bot))
    {
        Position escape = tank && (fire || final) ? spot : floor.Clear(*bot);
        if (Tactic move = TakeCover(bot, escape, 0.6f); move.response == Response::Move)
            return move;
    }
    if (tank && (bot->HealthBelowPct(65) || Casting(target) == FlameTorrent || EncounterAura(target, HardenSkin)))
        if (Tactic cd = TankCooldown(ai, bot->HealthBelowPct(45)); cd.response == Response::Cast)
            return cd;

    if (final)
    {
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;
        if (Tactic cd = DefendRaid(ai, raid, pull); cd.response == Response::Cast)
            return cd;
    }
    if (IsHealer(bot))
    {
        if (!final)
            if (Tactic dispel = Cleanse(ai, raid); dispel.response == Response::Cast)
                return dispel;
        if (Tactic heal = Heal(ai, raid, final); heal.response == Response::Cast)
            return heal;
    }

    // Don't let tank auto-attacks end a phase while the partner has
    // appreciably more health. Keep taunts available above.
    if (!final && tank && target->HealthBelowPct(28) && (target == first ? second : first)->HealthAbovePct(30))
        return { Response::PauseDamage, {}, {} };
    if (final && !tank && raid.main && first->GetVictim() != raid.main && first->GetVictim() == bot)
        return { Response::PauseDamage, {}, {} };
    // Establish melee threat before the first long pull or kite.
    if (tank && Fighting(target) && bot->GetVictim() != target && bot->IsWithinMeleeRange(target))
        return Tactic::Focus(target);
    if (final && tank)
        if (Tactic hit = CastAvailable(ai, first, { 31935, 20271, 57755, 45477, 33878, 23922, 35395 });
            hit.response == Response::Cast)
            return hit;
    if (Tactic move = PositionAt(bot, spot, final || floor.eruption ? 1.0f : 1.8f); move.response == Response::Move)
        return move;
    if (IsHealer(bot))
        return Tactic::Hold();
    if (!Fighting(target))
        return { Response::PauseDamage, {}, {} };

    if (final && !tank && IsTank(bot) && raid.main)
    {
        auto const& threat = first->GetThreatManager();
        if (threat.GetThreat(bot) >= 0.8f * threat.GetThreat(raid.main))
            return { Response::PauseDamage, {}, {} };
    }
    if (final || (fire && target == first && EncounterAura(first, Aegis)))
        if (Tactic burst = BurstDamage(ai, target); burst.response == Response::Cast)
            return burst;
    return Tactic::Focus(target);
}
}
