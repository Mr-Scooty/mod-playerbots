/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "DynamicObject.h"
#include "GameObject.h"
#include "InstanceScript.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Vehicle.h"
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
enum Encounter
{
    Arcurion,
    Asira,
    Benedictus
};

enum Creatures
{
    Tomb            = 54995,
    Warden          = 55549,
    Brute           = 54632,
    PurifyingBlast  = 55427,
    TwilightBlast   = 55468,
    WaterShell      = 55447,
    WaveOfTwilight  = 55469
};

Tactic FollowThrall(PlayerbotAI* ai, InstanceScript* instance)
{
    Player* bot = ai->GetBot();
    Player* leader = ai->GetMaster();
    if (!leader || !ai->HasRealPlayerMaster() || !leader->IsInWorld() || !leader->IsAlive() ||
        bot->GetGroup() != leader->GetGroup() || leader->GetMap() != bot->GetMap() || leader->IsBeingTeleported() ||
        ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return {};

    // Only follow a player who has actually taken the shortcut or boarded.
    if (bot->GetPositionX() > 4800.0f && leader->GetPositionX() < 4500.0f && instance->GetBossState(Arcurion) == DONE)
        if (GameObject* portal = bot->FindNearestGameObject(210026, 65.0f))
            if (!portal->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_NOT_SELECTABLE))
                return bot->GetGameObjectIfCanInteractWith(portal->GetGUID()) ?
                    Tactic::UseObject(portal) : Tactic::Move(portal->GetPosition());

    if (instance->GetBossState(Asira) != DONE || bot->GetPositionX() < 4200.0f)
        return {};
    Creature* mount = leader->GetVehicleCreatureBase();
    if ((!mount || mount->GetEntry() != Warden) && leader->GetPositionX() > 4000.0f)
        return {};

    std::vector<Creature*> drakes;
    bot->GetCreatureListWithEntryInGrid(drakes, Warden, 85.0f);
    Creature* nearest = nullptr;
    for (Creature* drake : drakes)
    {
        if (!drake->IsVisible() || !drake->IsAlive() || !drake->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) ||
            !drake->GetVehicleKit() || !drake->GetVehicleKit()->HasEmptySeat(0))
            continue;
        if (bot->GetNPCIfCanInteractWith(drake->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
            return Tactic::SpellClick(drake);
        if (!nearest || bot->GetExactDist(drake) < bot->GetExactDist(nearest))
            nearest = drake;
    }

    return nearest ? Tactic::Move(nearest->GetPosition()) : Tactic{};
}

Tactic AvoidWaves(Player* bot)
{
    std::vector<Hazard> pools;
    AddHazards(bot, pools, PurifyingBlast, 6.0f);
    AddHazards(bot, pools, TwilightBlast, 6.0f);
    if (Tactic move = Avoid(bot, pools); move.response == Response::Move)
        return move;

    if (Creature* shell = bot->FindNearestCreature(WaterShell, 42.0f))
        if (shell->HasAura(103688) && ClearApproach(*bot, *shell, pools))
            return TakeCover(bot, shell->GetPosition(), 2.5f);

    // The second wave travels along one of three parallel lanes. Leave
    // the lane before it arrives, keeping both sides of the platform usable.
    if (Creature* wave = bot->FindNearestCreature(WaveOfTwilight, 95.0f))
    {
        float dx = std::cos(wave->GetOrientation());
        float dy = std::sin(wave->GetOrientation());
        float x = bot->GetPositionX() - wave->GetPositionX();
        float y = bot->GetPositionY() - wave->GetPositionY();
        float across = y * dx - x * dy;
        if (x * dx + y * dy < -16.0f || std::abs(across) > 17.0f)
            return {};

        for (float edge : { std::copysign(19.0f, across), -std::copysign(19.0f, across) })
        {
            Position dest = bot->GetPosition();
            dest.m_positionX -= dy * (edge - across);
            dest.m_positionY += dx * (edge - across);
            if (ClearApproach(*bot, dest, pools))
                if (Tactic escape = TakeCover(bot, dest); escape.response == Response::Move && escape.point.GetPositionZ() > -118.0f)
                    return escape;
        }
    }
    return {};
}
}

Tactic HandleHourOfTwilight(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || bot->GetVehicle())
        return {};
    if (!bot->IsInCombat())
        return FollowThrall(ai, instance);

    if (instance->GetBossState(Arcurion) == IN_PROGRESS)
    {
        if (!IsTank(bot) && !IsHealer(bot))
            if (Creature* tomb = bot->FindNearestCreature(Tomb, 80.0f))
                if (bot->IsValidAttackTarget(tomb))
                    return Tactic::Focus(tomb);

        if (Creature* boss = instance->GetCreature(Arcurion))
            if (Casting(boss) == 102593)
                return Interrupt(ai, boss);
    }
    else if (instance->GetBossState(Asira) == IN_PROGRESS)
    {
        if (Creature* boss = instance->GetCreature(Asira))
            if (DynamicObject* cloud = boss->GetDynObject(103558))
                return Avoid(bot, { { cloud->GetPosition(), IsTank(bot) ? 14.0f : 9.5f } });
    }
    else if (instance->GetBossState(Benedictus) == IN_PROGRESS)
    {
        if (Tactic tactic = AvoidWaves(bot); tactic.response != Response::None)
            return tactic;
        if (IsHealer(bot))
            for (auto const& ref : bot->GetMap()->GetPlayers())
                if (Player* player = ref.GetSource())
                    if (player->IsAlive() && (player->HasAura(103363) || player->HasAura(103151)))
                        return DispelAlly(ai, player);
    }
    else if (!IsHealer(bot))
        if (Creature* brute = FindEnemy(bot, Brute, 65.0f))
            if (brute->HasAura(102860))
                return Tactic::Focus(brute);

    return {};
}
}
