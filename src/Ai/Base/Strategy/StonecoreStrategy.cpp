/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "DynamicObject.h"
#include "GameObject.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellMgr.h"
#include <algorithm>

namespace CataclysmDungeons
{
namespace
{
enum StonecoreEncounters
{
    Corborus,
    Slabhide,
    Ozruk,
    Azil
};

enum StonecoreCreatures
{
    RockBorer        = 43917,
    ThrashingCharge  = 43743,
    Stalactite       = 43159,
    LavaFissure      = 43242,
    GravityWell      = 42499,
    DevoutFollower   = 42428,
    StonecoreSentry  = 42695
};

enum StonecoreSpells
{
    CrystalBarrage   = 86881,
    Submerge         = 81629,
    Charging         = 81828,
    FallingRock      = 80654,
    CrystalStorm     = 92265,
    StormPulse       = 92301,
    GroundSlam       = 78903,
    Bulwark          = 78939,
    SpikeShield      = 78835,
    Shatter          = 78807,
    Paralyze         = 92426,
    Enrage           = 80467,
    EnergyShield     = 79050,
    SeismicShard     = 80511,
    ForceGrip        = 79351,
    ForceOfEarth     = 81459,
    Quake            = 81008,
    SpinningSlash    = 81568,
    Shockwave        = 80195,
    Flay             = 79922
};

// Keep retreats in the open space on the Azil side, away from any packs
// the party bypassed on the way to Ozruk.
Position const OzrukRoom = { 1496.0f, 1068.0f, 217.3f };

Tactic HideFromStorm(Player* bot, Creature* boss, std::vector<Hazard> const& hazards)
{
    if (!boss->IsWithinLOSInMap(bot))
        return Tactic::Hold();

    // A fallen stalactite is a collision object. Check the actual line of
    // sight from Slabhide before committing to a spot behind a rock.
    std::vector<GameObject*> cover;
    boss->GetGameObjectListWithEntryInGrid(cover, 204337, 36.0f);
    float nearest = 35.0f;
    Tactic retreat;
    for (GameObject* rock : cover)
    {
        if (!rock->isSpawned() || rock->GetExactDist2d(boss) < boss->GetCombatReach() ||
            std::abs(rock->GetPositionZ() - boss->GetPositionZ()) > 4.0f)
            continue;

        float angle = boss->GetAngle(rock);
        float dx = 4.0f * std::cos(angle);
        float dy = 4.0f * std::sin(angle);
        float x = rock->GetPositionX() + dx;
        float y = rock->GetPositionY() + dy;
        float z = rock->GetPositionZ();
        float distance = bot->GetExactDist2d(x, y);
        if (distance >= nearest)
            continue;

        float floor = bot->GetMapHeight(x, y, z + 3.0f, true, 12.0f);
        Position pos{ x, y, floor };
        if (!std::isfinite(floor) || std::abs(floor - z) > 2.0f || boss->IsWithinLOS(x, y, floor) ||
            std::any_of(hazards.begin(), hazards.end(), [&pos](Hazard const& hazard)
            { return pos.GetExactDist2d(hazard.center) < hazard.radius; }))
            continue;

        if (bot->IsWithinLOS(x, y, floor))
        {
            nearest = distance;
            retreat = Tactic::Dodge(pos);
            continue;
        }

        // From melee range the rock blocks the bot's direct route as well.
        // Approach a visible side first, then turn behind it.
        for (float side : { -1.0f, 1.0f })
        {
            Position corner{ rock->GetPositionX() - side * dy, rock->GetPositionY() + side * dx, z };
            float length = bot->GetExactDist2d(corner) + corner.GetExactDist2d(pos);
            if (length >= nearest || !ClearApproach(corner, pos, hazards))
                continue;

            if (Tactic move = TakeCover(bot, corner, 0.5f); move.response == Response::Move)
            {
                nearest = length;
                retreat = move;
            }
        }
    }
    return retreat;
}

Tactic RetreatFromOzruk(Player* bot, Creature* boss, float distance)
{
    std::vector<Hazard> hazards = { { boss->GetPosition(), distance } };
    if (Tactic retreat = Avoid(bot, hazards, &OzrukRoom, 19.0f); retreat.response != Response::None)
        return retreat;

    return Avoid(bot, hazards);
}

Tactic BreakParalyze(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    if (bot->HasAura(Paralyze))
        return {};

    // Free the closest stunned ally first. Melee without a bleed have
    // only a few seconds to run out of Shatter.
    Player* nearest = nullptr;
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (ally->IsAlive() && ally->HasAura(Paralyze) && bot->IsWithinDistInMap(ally, 40.0f) &&
                bot->IsWithinLOSInMap(ally) && (!nearest || boss->GetExactDist2d(ally) < boss->GetExactDist2d(nearest)))
                nearest = ally;

    return nearest ? DispelAlly(ai, nearest) : Tactic{};
}

Tactic HandleOzruk(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    bool heroic = bot->GetMap()->IsHeroic();
    if (heroic && bot->GetExactDist2d(boss) >= 17.0f)
        if (Tactic dispel = BreakParalyze(ai, boss); dispel.response != Response::None)
            return dispel;

    // If the tank runs too early Ozruk follows and moves the centre of
    // Shatter. Give the other melee a head start while he is still chasing.
    Aura* shield = EncounterAura(boss, SpikeShield);
    if (Casting(boss) == Shatter || (shield && shield->GetDuration() <= (boss->GetVictim() == bot ? 300 : 1200)))
    {
        if (bot->GetExactDist2d(boss) >= 17.0f)
            return Tactic::Hold();

        return RetreatFromOzruk(bot, boss, 17.0f);
    }

    if (Casting(boss) == GroundSlam)
    {
        if (!boss->HasInArc(float(M_PI), bot) || bot->GetExactDist2d(boss) >= 11.0f)
            return Tactic::Hold();

        return RetreatFromOzruk(bot, boss, 11.0f);
    }

    if (boss->GetVictim() == bot && boss->GetExactDist2d(OzrukRoom) > 10.0f &&
        bot->GetExactDist2d(OzrukRoom) > 4.0f)
        return PositionAt(bot, OzrukRoom);

    if (!heroic)
        return DispelBossAura(ai, boss, { Bulwark, Enrage });

    // Leave Bulwark up for casters. Reflect one periodic spell late
    // enough that its ticks will overlap Paralyze.
    if (Aura* bulwark = EncounterAura(boss, Bulwark))
    {
        if (bulwark->GetDuration() <= 5000 && !bot->HasAuraType(SPELL_AURA_PERIODIC_DAMAGE))
            return CastAvailable(ai, boss, { 589, 172, 8050, 8921 });
        return {};
    }

    return DispelBossAura(ai, boss, { Enrage });
}

Tactic DodgeCorborus(Player* bot, Creature* boss)
{
    std::vector<Hazard> hazards;
    if (DynamicObject* barrage = boss->GetDynObject(sSpellMgr->GetSpellIdForDifficulty(CrystalBarrage, boss)))
        hazards.push_back({ barrage->GetPosition(), 6.5f });

    // The charge runs from the warning creature across the eruption point.
    if (Creature* lane = bot->FindNearestCreature(ThrashingCharge, 45.0f))
        if (Casting(lane) == Charging)
            for (float dist = 0.0f; dist <= 40.0f; dist += 4.0f)
            {
                float x = lane->GetPositionX() + dist * std::cos(lane->GetOrientation());
                float y = lane->GetPositionY() + dist * std::sin(lane->GetOrientation());
                hazards.push_back({ { x, y, lane->GetPositionZ() }, 4.0f + dist * 0.25f });
            }

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    if (boss->HasAura(Submerge) && !IsHealer(bot))
        if (Creature* borer = FindEnemy(bot, RockBorer, 25.0f))
            return Tactic::Focus(borer);

    return {};
}

// Client jumps last about 0.73 s. A short hop on level ground keeps the
// server following the same arc, even for a stationary melee player.
Tactic RegainSight(Player* healer, Player* ally, std::vector<Hazard> const& hazards)
{
    // A well can split the party across the steps. Move into healing
    // range without crossing the well.
    float angle = healer->GetAngle(ally);
    float closest = healer->GetExactDist2d(ally);
    Tactic approach;
    for (float distance : { 7.0f, 12.0f, 16.0f })
        for (float offset : { 0.0f, 0.45f, -0.45f, 0.9f, -0.9f, 1.35f, -1.35f })
        {
            float x = healer->GetPositionX() + distance * std::cos(angle + offset);
            float y = healer->GetPositionY() + distance * std::sin(angle + offset);
            Position dest = { x, y, healer->GetPositionZ() };
            if (!ClearApproach(*healer, dest, hazards))
                continue;

            Tactic move = TakeCover(healer, dest);
            if (move.response != Response::Move)
                continue;

            float range = ally->GetExactDist2d(x, y);
            if (range < 34.0f && ally->IsWithinLOS(x, y, move.point.GetPositionZ() + 1.0f))
                return move;

            if (range < closest)
            {
                closest = range;
                approach = move;
            }
        }

    return approach;
}

Tactic FightFollowers(PlayerbotAI* ai, Creature* boss, std::vector<Hazard> const& hazards)
{
    Player* bot = ai->GetBot();
    bool shield = EncounterAura(boss, EnergyShield);
    bool healer = IsHealer(bot);
    Player* tank = nullptr;
    Player* threatened = nullptr;
    Unit* target = nullptr;
    uint32 largest = 0;
    uint32 nearby = 0;

    // Both waves pick targets before they reach the party. Intercept them
    // where they converge instead of chasing a single follower to its spawn.
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
    {
        Player* player = bot->GetMap()->GetPlayer(member.guid);
        if (!player || !player->IsAlive())
            continue;

        if (IsTank(player) && bot->IsWithinDistInMap(player, 75.0f))
            tank = player;

        if (!bot->IsWithinDistInMap(player, 45.0f))
            continue;

        Unit* wounded = nullptr;
        uint32 count = 0;
        for (Unit* enemy : player->getAttackers())
        {
            if (enemy->GetEntry() != DevoutFollower || !bot->IsValidAttackTarget(enemy))
                continue;

            if (bot->GetExactDist(enemy) < 8.0f)
                ++nearby;

            if (player->GetExactDist(enemy) > 9.0f)
                continue;

            ++count;
            if (!wounded || enemy->GetHealth() < wounded->GetHealth())
                wounded = enemy;
        }

        if (count > largest)
        {
            threatened = player;
            target = wounded;
            largest = count;
        }
    }

    if (tank == bot && bot->HealthBelowPct(55))
        if (Tactic defend = TankCooldown(ai, nearby >= 6 || bot->HealthBelowPct(35)); defend.response != Response::None)
            return defend;

    if (healer)
    {
        // Area damage can draw the entire wave onto a caster. Keep the
        // tank in reach, but cover the wave's victim while the tank is safe.
        bool tankInDanger = tank && tank->HealthBelowPct(65);
        bool swarmed = threatened && largest >= 3 && threatened->HealthBelowPct(80);
        Player* ally = swarmed && !tankInDanger ? threatened : tank;
        if (ally && (!bot->IsWithinDistInMap(ally, 36.0f) || !bot->IsWithinLOSInMap(ally)))
            if (Tactic move = RegainSight(bot, ally, hazards); move.response == Response::Move)
                return move;

        if (tankInDanger || swarmed)
        {
            if (ally == bot && !bot->HasAura(22812))
                if (Tactic bark = CastAvailable(ai, bot, { 22812 }); bark.response != Response::None)
                    return bark;

            // Rejuvenation allows an immediate Swiftmend without moving
            // Lifebloom off the tank.
            if (ally != tank && !ally->HasAura(774, bot->GetGUID()))
                if (Tactic hot = CastAvailable(ai, ally, { 774 }); hot.response != Response::None)
                    return hot;

            if (Tactic heal = HealFocusedTarget(ai, ally, true); heal.response != Response::None)
                return heal;

            return Tactic::Hold();
        }
    }

    // Bring the waves together for Thunder Clap, Blood Boil and similar
    // attacks. Seismic Shard and Gravity Well take precedence.
    if (tank && tank != bot && (shield || (largest >= 3 && threatened == bot)) &&
        bot->GetExactDist(tank) > 6.0f && ClearApproach(*bot, *tank, hazards))
        if (Tactic gather = PositionAt(bot, *tank); gather.response == Response::Move)
            return gather;

    if (healer)
        return {};

    if (Tactic aoe = HandleSwarm(ai, nearby, threatened != bot ? threatened : nullptr); aoe.response != Response::None)
        return aoe;

    bool melee = tank == bot || !PlayerbotAI::IsRanged(bot);
    if (target && (shield || (largest >= 3 && (tank != bot || threatened != bot))))
    {
        if (melee && !ClearApproach(*bot, *target, hazards))
            return Tactic::Hold();

        if (melee && bot->GetExactDist(target) > 6.0f)
            if (Tactic gather = PositionAt(bot, *target); gather.response == Response::Move)
                return gather;

        return Tactic::Focus(target);
    }

    if (!shield && bot->IsValidAttackTarget(boss))
        return Tactic::Focus(boss);

    return melee ? Tactic::Hold() : Tactic{};
}

Tactic StonecorePacks(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    std::vector<Creature*> enemies;
    bot->GetCreatureListWithEntryInGrid(enemies, 0, 80.0f);
    std::vector<Hazard> hazards;
    bool wait = false;
    Creature* cone = nullptr;
    for (Creature* enemy : enemies)
    {
        if (!enemy->IsAlive() || !enemy->IsInCombat())
            continue;

        if (Spell* spell = enemy->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        {
            if (Casting(enemy) == Quake && spell->GetRemainingCastTime() <= 550 && bot->IsWithinLOSInMap(enemy))
                return JumpInPlace(bot);

            if (Casting(enemy) == ForceOfEarth)
                if (Tactic stop = Interrupt(ai, enemy); stop.response != Response::None)
                    return stop;
        }

        if (!bot->IsWithinDistInMap(enemy, 22.0f))
            continue;

        if (enemy->HasAura(SpinningSlash))
        {
            hazards.push_back({ enemy->GetPosition(), 6.5f });
            if (enemy == bot->GetVictim())
                wait = true;
        }
        else if (enemy->HasAura(Flay) || Casting(enemy) == Flay || Casting(enemy) == Shockwave)
            cone = enemy;
    }

    if (cone)
        if (Tactic move = StepAside(bot, cone, float(M_PI), Casting(cone) == Shockwave ? 20.0f : 4.0f, hazards);
            move.response == Response::Move)
            return move;

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    return wait ? Tactic::Hold() : Tactic{};
}
}

Tactic Stonecore(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (instance->GetBossState(Corborus) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Corborus))
            return DodgeCorborus(bot, boss);

    if (instance->GetBossState(Ozruk) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Ozruk))
            return HandleOzruk(ai, boss);

    if (instance->GetBossState(Slabhide) == IN_PROGRESS)
    {
        std::vector<Hazard> hazards;
        AddHazards(bot, hazards, LavaFissure, 6.5f);

        // The trigger itself is up in the ceiling. Use its shadow on the floor.
        std::vector<Creature*> rocks;
        bot->GetCreatureListWithEntryInGrid(rocks, Stalactite, 110.0f);
        for (Creature* rock : rocks)
            if (DynamicObject* shade = rock->GetDynObject(FallingRock))
                if (bot->GetExactDist2d(shade) < 15.0f)
                    hazards.push_back({ shade->GetPosition(), 3.5f });

        if (Creature* boss = instance->GetCreature(Slabhide))
            if (bot->GetMap()->IsHeroic() && (Casting(boss) == CrystalStorm || boss->HasAura(StormPulse) ||
                (boss->HasReactState(REACT_PASSIVE) && !boss->IsGravityDisabled() && !boss->isMoving())))
                if (Tactic cover = HideFromStorm(bot, boss, hazards); cover.response != Response::None)
                    return cover;

        return Avoid(bot, hazards);
    }

    if (instance->GetBossState(Azil) == IN_PROGRESS)
    {
        Creature* boss = instance->GetCreature(Azil);
        if (!boss)
            return {};

        std::vector<Hazard> hazards;
        AddHazards(bot, hazards, GravityWell, 11.0f);
        if (Casting(boss) == EnergyShield)
            hazards.push_back({ boss->GetPosition(), 6.0f });
        if (DynamicObject* shard = boss->GetDynObject(SeismicShard))
            hazards.push_back({ shard->GetPosition(), 5.5f });

        // A melee player holding at the edge of a well can still
        // interrupt the grip without stepping into the well.
        Tactic dodge = Avoid(bot, hazards);
        if (dodge.response == Response::Move)
            return dodge;

        if (Casting(boss) == ForceGrip)
            if (Tactic stop = Interrupt(ai, boss); stop.response != Response::None)
                return stop;

        if (dodge.response == Response::Hold)
            return dodge;

        return FightFollowers(ai, boss, hazards);
    }

    if (!IsTank(bot) && !IsHealer(bot) && instance->GetBossState(Slabhide) == DONE)
        if (Creature* sentry = FindEnemy(bot, StonecoreSentry, 30.0f))
            if (bot->IsInCombat() || (sentry->GetVictim() && bot->IsInPartyWith(sentry->GetVictim())))
                return Tactic::Focus(sentry);

    return bot->IsInCombat() ? StonecorePacks(ai) : Tactic{};
}
}
