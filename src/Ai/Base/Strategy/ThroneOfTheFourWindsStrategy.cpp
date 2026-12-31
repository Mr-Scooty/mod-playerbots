/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "DBCStores.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "ScriptMgr.h"
#include "SpellAuras.h"
#include <algorithm>
#include <cmath>
#include <iterator>

namespace CataclysmDungeons
{
namespace
{
enum Platform : uint8 { Entrance, West, North, East, Outside };
enum InstanceData : uint32 { Conclave = 0, Alakir = 1, Anshal = 2, Nezir = 3, Rohash = 4, JetsClosed = 15 };
constexpr uint32 CouncilBoss[] = { 0, Anshal, Nezir, Rohash };
constexpr uint32 JetStream = 84610;
constexpr uint32 Slipstream = 47066;
constexpr uint32 EyeOfTheStorm = 82724;
constexpr uint32 LightningRod = 89668;
constexpr uint32 LightningRodActive = 89666;

Position const Platforms[] =
{
    { -287.8f, 816.7f, 199.57f }, { -48.0f, 1053.4f, 199.57f },
    { 189.4f, 812.6f, 199.57f }, { -51.5f, 576.2f, 199.57f }
};

// The first pad on each island leads clockwise, the second counterclockwise.
constexpr uint32 Pads[][2] = { { 6274, 6290 }, { 6276, 6275 }, { 6278, 6277 }, { 6280, 6279 } };

Platform Island(Player* player)
{
    for (uint8 i = 0; i < std::size(Platforms); ++i)
        if (player->GetExactDist2d(Platforms[i]) < 84.0f)
            return Platform(i);

    return Outside;
}

// RaidRecruitment sets these roles even though this is not a Dungeon Finder
// group. Use the fixed roster order so deaths do not reshuffle assignments.
Platform Assignment(Player* bot, Player* leader, Platform leadIsland)
{
    Group* group = bot->GetGroup();
    uint8 role = group->GetLfgRoles(bot->GetGUID());
    uint8 leadRole = group->GetLfgRoles(leader->GetGUID());
    if (role == lfg::PLAYER_ROLE_TANK)
    {
        if (leadRole == lfg::PLAYER_ROLE_TANK && (leadIsland == North || leadIsland == West))
            return leadIsland == North ? West : North;
        return (group->GetMemberFlags(bot->GetGUID()) & MEMBER_FLAG_MAINTANK) ? West : North;
    }

    uint32 index = 0;
    for (Group::MemberSlot const& slot : group->GetMemberSlots())
    {
        if (slot.guid == bot->GetGUID())
            break;
        if (slot.roles == role && slot.guid != leader->GetGUID())
            ++index;
    }

    if (role == lfg::PLAYER_ROLE_HEALER)
    {
        // Put one healer on each platform before doubling up.
        uint32 first = leadRole == role && leadIsland != Outside && leadIsland != Entrance ? uint32(leadIsland) : 0;
        return Platform(1 + (first + index) % 3);
    }

    // Give the two melee bosses extra damage to handle the adds and
    // Nezir's larger health pool. Reserve the player's own place first.
    constexpr Platform damage[] = { West, North, East, North, West };
    if (leadRole == role)
        for (size_t i = 0; i <= index && i < std::size(damage); ++i)
            if (damage[i] == leadIsland)
            {
                ++index;
                break;
            }

    return damage[index % std::size(damage)];
}

Tactic Cross(Player* bot, InstanceScript* raid, Platform from, Platform to)
{
    if (raid->GetData(JetsClosed) || bot->HasAura(JetStream))
        return Tactic::Hold();

    bool clockwise = (to + 4 - from) % 4 <= 2;
    if (from == East && to == West)
        clockwise = false; // Cross via Nezir.
    if (AreaTriggerEntry const* pad = sAreaTriggerStore.LookupEntry(Pads[from][clockwise ? 0 : 1]))
        return { Response::RideWind, { pad->Pos.X, pad->Pos.Y, 199.57f }, {}, 0, true };

    return Tactic::Hold();
}

Tactic Council(PlayerbotAI* ai, Player* leader, InstanceScript* raid)
{
    Player* bot = ai->GetBot();
    Platform current = Island(bot);
    Platform lead = Island(leader);
    bool fighting = raid->GetBossState(Conclave) == IN_PROGRESS;
    if (current == Outside || lead == Outside || lead == Entrance)
        return !fighting && current == Entrance && lead == Entrance ? Tactic{} : Tactic::Hold();

    Platform assigned = Assignment(bot, leader, lead);
    Creature* boss = raid->GetCreature(CouncilBoss[assigned]);
    if (!boss || !boss->IsAlive())
        return Tactic::Hold();

    // Once a boss is gathering strength, help finish a surviving platform.
    if (fighting && boss->GetHealth() == 1)
        for (Platform other : { North, West, East })
            if (Creature* member = raid->GetCreature(CouncilBoss[other]))
                if (member->IsAlive() && member->GetHealth() > 1)
                {
                    assigned = other;
                    boss = member;
                    break;
                }

    if (current != assigned)
        return Cross(bot, raid, current, assigned);
    if (!fighting || boss->GetHealth() <= 1)
        return Tactic::Hold();

    std::vector<Hazard> hazards;
    if (current == West)
        AddHazards(bot, hazards, 46246, 11.0f); // Soothing Breeze
    else if (current == North)
        AddHazards(bot, hazards, 46186, 8.0f);  // Ice Patch
    else
        AddHazards(bot, hazards, 46207, 6.0f);  // Tornado

    if (Tactic avoid = Avoid(bot, hazards, &Platforms[current], 57.0f, 4.0f); avoid.response != Response::None)
        return avoid;

    if (bot->GetExactDist2d(Platforms[current]) > 35.0f)
    {
        Position point = Platforms[current];
        float angle = point.GetAngle(bot);
        point.m_positionX += 22.0f * std::cos(angle);
        point.m_positionY += 22.0f * std::sin(angle);
        return Tactic::Move(point);
    }

    if (IsHealer(bot))
        return Tactic::Hold();

    if (current == West)
        if (Creature* creeper = FindEnemy(bot, 45812, 45.0f))
            if (!IsTank(bot) || boss->GetVictim() == bot)
                return Tactic::Focus(creeper);

    return Tactic::Focus(boss);
}

Tactic InFlight(Player* bot, Player* leader, Creature* boss)
{
    // Keep the raid at the leader's altitude, with separation for Lightning
    // Rod. A cloud fills its entire altitude band regardless of horizontal range.
    bool rod = bot->HasAura(LightningRod) || bot->HasAura(LightningRodActive);
    float height = leader->HasAura(EyeOfTheStorm) ? leader->GetPositionZ() : bot->GetPositionZ();
    float angle = boss->GetAngle(leader) + (rod ? 1.5f : 0.0f);
    std::vector<Creature*> clouds;
    bot->GetCreatureListWithEntryInGrid(clouds, 48190, 200.0f);
    for (Creature* cloud : clouds)
        if (std::abs(cloud->GetPositionZ() - height) <= 12.0f)
            height = cloud->GetPositionZ() - 18.0f;

    Position point(boss->GetPositionX() + 40.0f * std::cos(angle), boss->GetPositionY() + 40.0f * std::sin(angle),
        std::clamp(height, 190.0f, 335.0f));
    if (bot->GetExactDist(point) > 7.0f)
        return { Response::RideWind, point, {}, 0, true };

    return IsHealer(bot) ? Tactic::Hold() : Tactic::Focus(boss);
}

Tactic FinalPlatform(Player* bot, Player* leader, InstanceScript* raid)
{
    Creature* boss = raid->GetCreature(Alakir);
    if (!boss || !boss->IsAlive())
        return {};

    if (raid->GetBossState(Alakir) != IN_PROGRESS)
    {
        // Only board once the player takes a slipstream or reaches the center.
        if (leader->GetExactDist2d(boss) > 75.0f && !leader->HasAura(87740) &&
            (!leader->GetVehicleBase() || leader->GetVehicleBase()->GetEntry() != Slipstream))
            return Tactic::Hold();
        if (bot->GetExactDist2d(boss) <= 75.0f)
            return Tactic::Hold();
        if (Creature* wind = bot->FindNearestCreature(Slipstream, 85.0f))
        {
            if (bot->GetNPCIfCanInteractWith(wind->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
                return Tactic::SpellClick(wind);
            // A bot can finish the Conclave near the rim, out of click range.
            if (bot->GetExactDist2d(wind) > 5.0f)
                return Tactic::Move({ wind->GetPositionX(), wind->GetPositionY(), 199.57f });
        }
        return Tactic::Hold();
    }

    if (bot->HasAura(EyeOfTheStorm))
        return InFlight(bot, leader, boss);

    if (bot->GetExactDist2d(boss) > 75.0f)
        return Tactic::Hold();

    if (EncounterAura(boss, 88290) && !IsHealer(bot) && !(bot->GetGroup()->GetMemberFlags(bot->GetGUID()) & MEMBER_FLAG_MAINTANK))
        if (Creature* add = FindEnemy(bot, 47175, 60.0f))
            return Tactic::Focus(add);

    if (bot->GetExactDist2d(boss) > 41.0f)
    {
        float angle = boss->GetAngle(bot);
        return Tactic::Move({ boss->GetPositionX() + 37.0f * std::cos(angle), boss->GetPositionY() + 37.0f * std::sin(angle),
            boss->GetHomePosition().GetPositionZ() });
    }

    return IsHealer(bot) ? Tactic::Hold() : Tactic::Focus(boss);
}
}

Tactic HandleFourWinds(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Player* leader = ai->GetMaster();
    InstanceScript* raid = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!raid || !group || !group->isRaidGroup() || !leader || leader == bot || !leader->IsInWorld() ||
        !leader->IsInMap(bot) || leader->GetGroup() != group || !group->GetLfgRoles(bot->GetGUID()) ||
        ai->HasStrategy("stay", ai->GetState()))
        return {};

    if (bot->GetVehicle() || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    if (raid->GetBossState(Conclave) != DONE)
        return Council(ai, leader, raid);

    return FinalPlatform(bot, leader, raid);
}

bool RideWind(PlayerbotAI* ai, Position const& destination)
{
    Player* bot = ai->GetBot();
    if (bot->GetMapId() != 754 || bot->GetMap()->IsHeroic() || bot->GetVehicle() || !ai->CanMove() ||
        ai->HasStrategy("stay", ai->GetState()) || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return false;

    bool flying = bot->HasAura(EyeOfTheStorm);
    if (!flying)
    {
        Platform current = Island(bot);
        if (current == Outside || bot->HasAura(JetStream))
            return false;
        for (uint32 id : Pads[current])
            if (AreaTriggerEntry const* pad = sAreaTriggerStore.LookupEntry(id))
                if (destination.GetExactDist2d(pad->Pos.X, pad->Pos.Y) < 1.0f && bot->GetExactDist2d(destination) < 3.0f)
                {
                    // Discard the approach path so it cannot resume across the gap after landing.
                    bot->GetMotionMaster()->Clear();
                    bot->StopMoving();
                    return sScriptMgr->OnAreaTrigger(bot, pad);
                }
    }

    float x, y, z;
    if (bot->GetMotionMaster()->GetDestination(x, y, z) && destination.GetExactDist(x, y, z) < 1.0f)
        return true;

    if (bot->IsNonMeleeSpellCast(false))
        ai->InterruptSpell();
    bot->GetMotionMaster()->Clear();
    if (flying)
        bot->AddUnitMovementFlag(MOVEMENTFLAG_FLYING);
    bot->GetMotionMaster()->MovePoint(0, destination, false);
    return true;
}
}
