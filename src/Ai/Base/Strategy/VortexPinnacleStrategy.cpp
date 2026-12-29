/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */


#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "CreatureAI.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"

namespace CataclysmDungeons
{
namespace
{
enum PinnacleEncounters
{
    Ertan,
    Altairus,
    Asaad
};

enum PinnacleCreatures
{
    ErtansVortex        = 46007,
    SkyfallStar         = 52019,
    TempleAdept         = 45935,
    UnstableField       = 46492,
    CompletedField      = 47000
};

enum PinnacleSpells
{
    StormsEdge          = 86310,
    Wind                = 88244,
    ChillingBreath      = 88308,
    Supremacy           = 86930,
    GroundingField      = 87726,
    SlipstreamTransit   = 85063
};

Position const WindCenter = { -1216.12f, 64.026f, 734.26f };

struct Slipstream
{
    uint32 first;
    uint32 last;
    Position landing;
};

Slipstream const Routes[] =
{
    // Match the instance's slipstream slots, including both entrance shortcuts.
    { 3, 5, { -906.08f, -176.51f, 664.51f } },
    { 6, 10, { -1193.67f, 472.84f, 634.87f } },
    { 11, 11, { -337.63f, 15.31f, 626.98f } },
    { 12, 12, { -906.08f, -176.51f, 664.51f } },
    { 13, 13, { -1193.67f, 472.84f, 634.87f } }
};

Tactic FollowSlipstream(PlayerbotAI* ai, InstanceScript* instance)
{
    Player* bot = ai->GetBot();
    Player* leader = ai->GetMaster();
    if (!leader)
        leader = ai->GetGroupLeader();

    if (!leader || leader == bot || !leader->IsInMap(bot) || !bot->IsInPartyWith(leader) ||
        !leader->IsAlive() || ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return {};

    for (Slipstream const& route : Routes)
    {
        Creature* start = instance->GetCreature(route.first);
        if (!start || !start->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) ||
            !bot->IsWithinDistInMap(start, 60.0f) || std::abs(bot->GetPositionZ() - start->GetPositionZ()) > 12.0f)
            continue;

        // Do not leave a platform until the leader actually takes the ride.
        bool follow = leader->GetExactDist(route.landing) < 75.0f;
        if (Unit* vehicle = leader->GetVehicleBase())
            for (uint32 slot = route.first; slot <= route.last; ++slot)
                if (vehicle->GetGUID() == instance->GetGuidData(slot))
                    follow = true;

        if (!follow)
            continue;

        if (bot->GetNPCIfCanInteractWith(start->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
            return Tactic::SpellClick(start);

        return PositionAt(bot, *start);
    }

    return {};
}

Position RadialPosition(Creature* boss, float angle, float distance, float floor)
{
    return { boss->GetPositionX() + distance * std::cos(angle), boss->GetPositionY() + distance * std::sin(angle), floor };
}

Tactic Cyclones(Player* bot, Creature* boss)
{
    float distance = bot->GetExactDist2d(boss);
    bool pulledIn = boss->HasAura(StormsEdge) || boss->FindNearestCreature(ErtansVortex, 12.0f);
    if (distance > 17.0f || (pulledIn && distance < 11.0f))
        return PositionAt(bot, RadialPosition(boss, boss->GetAngle(bot), 14.0f, boss->GetPositionZ()));

    if (pulledIn)
        return Tactic::Hold();

    return {};
}

Tactic FaceWind(Player* bot, Creature* boss)
{
    bool tank = IsTank(bot);
    if (Casting(boss) == ChillingBreath)
    {
        // Step out of the aimed 120 degree cone, even on the upwind side.
        if (!boss->HasInArc(2.0f * float(M_PI) / 3.0f, bot))
            return Tactic::Hold();

        float side = std::sin(boss->GetRelativeAngle(bot)) >= 0.0f ? 1.0f : -1.0f;
        return PositionAt(bot, RadialPosition(boss, boss->GetOrientation() + side * 1.4f, tank ? 3.0f : 7.0f, WindCenter.GetPositionZ()));
    }

    // Lead the dragon back across the middle before choosing a wind side.
    if (tank && boss->GetVictim() == bot && boss->GetExactDist2d(WindCenter) > 5.0f)
    {
        float angle = boss->GetAngle(WindCenter);
        return PositionAt(bot, { WindCenter.GetPositionX() + 10.0f * std::cos(angle),
                                 WindCenter.GetPositionY() + 10.0f * std::sin(angle), WindCenter.GetPositionZ() });
    }

    Creature* current = bot->GetMap()->GetCreature(boss->AI()->GetGUID(1));
    if (!current || !current->HasAura(Wind))
        return {};

    // Keep a stable spread for Chilling Breath across changes in wind.
    float angle = WindCenter.GetAngle(current);
    if (!tank)
    {
        uint8 slot = 0;
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            if (member.guid == bot->GetGUID())
                break;
            ++slot;
        }
        angle += (float(slot % 5) - 2.0f) * 0.48f;
    }

    // Altairus hovers ten yards above the floor. A tank standing at the
    // outer edge of melee reach would pull him round with each wind shift.
    float distance = tank ? 3.0f : (PlayerbotAI::IsRanged(bot) ? 17.0f : 9.0f);
    Position position = RadialPosition(boss, angle, distance, WindCenter.GetPositionZ());
    if (position.GetExactDist2d(WindCenter) > 32.0f)
        position = RadialPosition(boss, angle, 6.0f, WindCenter.GetPositionZ());

    return PositionAt(bot, position, tank ? 0.9f : 2.0f);
}

Tactic Shelter(Player* bot, Creature* boss)
{
    // Read the same three corners the server tests for storm damage. The
    // protective aura itself starts after the first damaging tick.
    if (boss->HasAura(Supremacy) || boss->FindNearestCreature(UnstableField, 90.0f) ||
        boss->FindNearestCreature(CompletedField, 90.0f))
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
        for (uint32 corner = 0; corner < 3; ++corner)
        {
            Creature* target = bot->GetMap()->GetCreature(boss->AI()->GetGUID(corner));
            if (!target)
                return {};

            x += target->GetPositionX();
            y += target->GetPositionY();
            z += target->GetPositionZ();
        }

        return PositionAt(bot, { x / 3.0f, y / 3.0f, z / 3.0f });
    }

    if (!IsTank(bot) && !IsHealer(bot))
        if (Creature* star = FindEnemy(bot, SkyfallStar, 55.0f))
            return Tactic::Focus(star);

    return {};
}
}

Tactic VortexPinnacle(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (instance->GetBossState(Ertan) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Ertan))
            return Cyclones(bot, boss);

    if (instance->GetBossState(Altairus) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Altairus))
            return FaceWind(bot, boss);

    if (instance->GetBossState(Asaad) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Asaad))
            return Shelter(bot, boss);

    if (bot->HasAura(SlipstreamTransit))
        return Tactic::Hold();

    if (!bot->IsInCombat())
        return FollowSlipstream(ai, instance);

    if (instance->GetBossState(Altairus) == DONE && !IsTank(bot) && !IsHealer(bot))
        if (Creature* adept = FindEnemy(bot, TempleAdept, 35.0f))
            if (!adept->HasAura(GroundingField))
                return Tactic::Focus(adept);

    return {};
}
}
