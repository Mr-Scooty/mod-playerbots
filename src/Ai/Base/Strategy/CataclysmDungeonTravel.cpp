/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "GameObject.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Transport.h"
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
constexpr uint32 MakersLift = 207547;
constexpr uint32 JellyfishLift = 207209;

uint32 LiftEntry(Player* bot)
{
    if (bot->GetMapId() == 644)
        return MakersLift;
    if (bot->GetMapId() == 643 && bot->GetMap()->IsHeroic())
        return JellyfishLift;
    return 0;
}

GameObject* GetLift(Player* bot, TransportBase* transport)
{
    if (!transport)
        return nullptr;

    GameObject* lift = bot->GetMap()->GetGameObject(transport->GetTransportGUID());
    return lift && lift->GetEntry() == LiftEntry(bot) ? lift : nullptr;
}

GameObject* LeadersLift(PlayerbotAI* ai)
{
    Player* leader = ai->GetMaster();
    if (!leader || !leader->IsInWorld() || leader->GetMap() != ai->GetBot()->GetMap())
        return nullptr;

    return GetLift(ai->GetBot(), leader->GetTransport());
}

bool AtLanding(GameObject* lift)
{
    float z = lift->GetPositionZ();
    if (lift->GetEntry() == JellyfishLift)
        return std::abs(z - 253.71f) < 0.1f || std::abs(z - 791.2f) < 0.1f;

    return std::abs(z - 79.3f) < 0.8f || std::abs(z - 330.1f) < 0.8f || std::abs(z - 418.7f) < 0.8f;
}

bool OnLanding(Player* bot, GameObject* lift)
{
    if (!lift || !AtLanding(lift) || bot->GetExactDist2d(lift) > 36.0f)
        return false;

    // The jellyfish's walkable surface rises from about five yards
    // above its origin at the rim to eight and a half at the centre.
    float height = bot->GetPositionZ() - lift->GetPositionZ();
    if (lift->GetEntry() == JellyfishLift)
        return height > 4.0f && height < 10.0f;
    return std::abs(height) <= 2.0f;
}

GameObject* ExitLanding(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Player* leader = ai->GetMaster();
    float heightTolerance = LiftEntry(bot) == JellyfishLift ? 5.0f : 3.0f;
    if (!leader || !leader->IsInWorld() || leader->GetMap() != bot->GetMap() || leader->GetTransport() ||
        std::abs(bot->GetPositionZ() - leader->GetPositionZ()) > heightTolerance)
        return nullptr;

    GameObject* lift = bot->FindNearestGameObject(LiftEntry(bot), 36.0f);
    if (OnLanding(bot, lift) && leader->GetExactDist2d(lift) > 23.0f &&
        (bot->GetExactDist2d(lift) < 25.0f || bot->GetExactDist2d(leader) < 8.0f))
        return lift;

    return nullptr;
}

Tactic FollowOntoLift(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (GetLift(bot, bot->GetTransport()) || OnLanding(bot, LeadersLift(ai)) || ExitLanding(ai))
        return Tactic::Hold();

    return {};
}

bool WalkOnDeck(PlayerbotAI* ai, GameObject* lift, float angle, float radius)
{
    Player* bot = ai->GetBot();
    float height = lift->GetEntry() == JellyfishLift ? (radius < 25.0f ? 7.5f : 6.0f) : 0.5f;
    Position edge{ lift->GetPositionX() + radius * std::cos(angle), lift->GetPositionY() + radius * std::sin(angle),
                   lift->GetPositionZ() + height };
    if (lift->GetEntry() == JellyfishLift)
    {
        float floor = bot->GetMap()->GetHeight(bot->GetPhaseShift(), edge.GetPositionX(), edge.GetPositionY(),
                                                lift->GetPositionZ() + 10.0f, true, 7.0f);
        if (std::abs(floor - edge.GetPositionZ()) < 2.0f)
            edge.m_positionZ = floor;
    }

    if (!ai->CanMove() || !bot->IsWithinLOS(edge.GetPositionX(), edge.GetPositionY(), edge.GetPositionZ() + 1.0f))
        return false;

    bot->GetMotionMaster()->Clear();
    bot->GetMotionMaster()->MovePoint(0, edge, false);
    return true;
}
}

// The regular transport scan handles moving boats. The lift is a static
// transport with local passenger offsets normally supplied by a client.
bool UpdateDungeonLift(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (!LiftEntry(bot))
        return false;

    if (GameObject* lift = GetLift(bot, bot->GetTransport()))
    {
        if (!AtLanding(lift) || (LeadersLift(ai) == lift && bot->GetExactDist2d(lift) <= 25.0f))
            return true;
        bot->GetTransport()->RemovePassenger(bot);
    }

    if (!bot->IsAlive() || bot->IsInCombat() || bot->GetTransport() || bot->GetVehicle() || bot->IsBeingTeleported())
        return false;

    GameObject* lift = LeadersLift(ai);
    if (ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return false;

    if (!lift)
    {
        if (GameObject* landing = ExitLanding(ai))
            if (bot->GetExactDist2d(landing) < 25.0f)
                return WalkOnDeck(ai, landing, landing->GetAngle(ai->GetMaster()), landing->GetEntry() == JellyfishLift ? 33.0f : 28.0f);
        return false;
    }

    if (!OnLanding(bot, lift))
        return false;

    if (bot->GetExactDist2d(lift) > 21.0f)
    {
        // There is no navmesh on the movable deck. Walk the last few yards
        // directly, only while the deck is level with this landing.
        return WalkOnDeck(ai, lift, lift->GetAngle(bot), 17.0f);
    }

    bot->GetMotionMaster()->Clear();
    bot->StopMoving();
    TransportBase* transport = lift->ToTransportBase();
    Position& offset = bot->m_movementInfo.transport.pos;
    offset.Relocate(bot);
    float orientation = offset.GetOrientation();
    transport->CalculatePassengerOffset(offset.m_positionX, offset.m_positionY, offset.m_positionZ, &orientation);
    offset.SetOrientation(orientation);
    transport->AddPassenger(bot);
    return true;
}

Tactic FollowDungeonRoute(PlayerbotAI* ai)
{
    if (LiftEntry(ai->GetBot()))
        return FollowOntoLift(ai);

    return {};
}
}
