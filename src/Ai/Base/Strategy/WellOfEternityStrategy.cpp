/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "GameObject.h"
#include "InstanceScript.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Vehicle.h"

namespace CataclysmDungeons
{
namespace
{
enum Encounter
{
    Perotharn,
    Azshara,
    Mannoroth
};

enum Creatures
{
    FelFlamesStalker = 57329,
    SearchingEye     = 55868,
    HuntingEye       = 55879,
    HandOfTheQueen   = 54728,
    ArcaneBomb       = 54865,
    BronzeDrake      = 57107,
    Debilitator      = 55762,
    Varothen         = 55419,
    Blade            = 55837,
    FelFlames        = 55502
};

Tactic FollowParty(PlayerbotAI* ai, InstanceScript* instance)
{
    Player* bot = ai->GetBot();
    Player* leader = ai->GetMaster();
    if (!leader || !ai->HasRealPlayerMaster() || !leader->IsInWorld() || !leader->IsAlive() ||
        bot->GetGroup() != leader->GetGroup() || leader->GetMap() != bot->GetMap() || leader->IsBeingTeleported() ||
        ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return {};

    // Leave the crystals and the choice to depart to the player.
    if (instance->GetBossState(Azshara) == DONE && bot->GetPositionZ() > 215.0f)
    {
        Creature* mount = leader->GetVehicleCreatureBase();
        if ((mount && mount->GetEntry() == BronzeDrake) || leader->GetPositionZ() < 60.0f)
        {
            std::vector<Creature*> drakes;
            bot->GetCreatureListWithEntryInGrid(drakes, BronzeDrake, 90.0f);
            Creature* nearest = nullptr;
            for (Creature* drake : drakes)
            {
                if (!drake->IsAlive() || !drake->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) ||
                    !drake->GetVehicleKit() || !drake->GetVehicleKit()->HasEmptySeat(0))
                    continue;
                if (bot->GetNPCIfCanInteractWith(drake->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
                    return Tactic::SpellClick(drake);
                if (!nearest || bot->GetExactDist(drake) < bot->GetExactDist(nearest))
                    nearest = drake;
            }
            if (nearest)
                return Tactic::Move(nearest->GetPosition());
        }
    }

    if (leader->GetVehicle() || bot->GetExactDist(leader) < 145.0f || instance->GetBossState(Perotharn) != DONE)
        return {};

    // Menu options are one-based in the tactic. The instance checks unlocks.
    uint8 option = 0;
    if (leader->GetPositionZ() < 60.0f && instance->GetBossState(Azshara) == DONE)
        option = 4;
    else if (leader->GetPositionZ() > 215.0f)
        option = 3;
    else if (leader->GetPositionX() > 3420.0f && leader->GetPositionY() < -4980.0f)
        option = 2;
    else if (leader->GetExactDist2d(3222.0f, -5004.0f) < 45.0f)
        option = 1;

    if (option)
    {
        uint32 const devices[] = { 209998, 209997, 210000, 209999 };
        for (uint32 id : devices)
            if (id != devices[option - 1])
                if (GameObject* device = bot->FindNearestGameObject(id, 75.0f))
                    if (!device->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_NOT_SELECTABLE | GO_FLAG_LOCKED))
                    {
                        if (bot->GetGameObjectIfCanInteractWith(device->GetGUID()))
                            return { Response::UseObject, {}, device->GetGUID(), 0, false, option };
                        return Tactic::Move(device->GetPosition());
                    }
    }

    return {};
}
}

Tactic HandleWellOfEternity(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || bot->GetVehicle() || bot->IsCharmed())
        return {};

    std::vector<Hazard> hazards;
    if (instance->GetBossState(Perotharn) == IN_PROGRESS)
    {
        if (bot->HasAura(102994))
        {
            AddHazards(bot, hazards, SearchingEye, 10.0f);
            AddHazards(bot, hazards, HuntingEye, 10.0f);
            if (Tactic escape = Avoid(bot, hazards); escape.response == Response::Move)
                return escape;
            return Tactic::Hold();
        }
        AddHazards(bot, hazards, FelFlamesStalker, 6.0f);
        return Avoid(bot, hazards);
    }

    if (instance->GetBossState(Azshara) == IN_PROGRESS)
    {
        if (Creature* queen = instance->GetCreature(Azshara))
            if (Casting(queen) == 103241)
                if (Tactic interrupt = Interrupt(ai, queen); interrupt.response != Response::None)
                    return interrupt;

        if (!IsHealer(bot))
            if (Creature* hand = FindEnemy(bot, HandOfTheQueen, 90.0f))
                return Tactic::Focus(hand);

        AddHazards(bot, hazards, ArcaneBomb, 7.0f);
        if (Tactic escape = Avoid(bot, hazards); escape.response == Response::Move)
            return escape;

        if (!IsHealer(bot))
            for (uint32 entry : { 54884, 54882, 54883 })
                if (Creature* magus = FindEnemy(bot, entry, 100.0f))
                    return Tactic::Focus(magus);
    }
    else if (instance->GetBossState(Mannoroth) == IN_PROGRESS)
    {
        AddHazards(bot, hazards, FelFlames, 4.5f);
        if (Tactic escape = Avoid(bot, hazards); escape.response == Response::Move)
            return escape;
        if (IsHealer(bot))
            return {};

        Creature* captain = FindEnemy(bot, Varothen, 120.0f);
        if (!captain || !IsTank(bot))
            if (Creature* demon = FindEnemy(bot, Debilitator, 120.0f))
                return Tactic::Focus(demon);

        if (captain)
            return Tactic::Focus(captain);

        if (Creature* blade = bot->FindNearestCreature(Blade, 100.0f))
            if (blade->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK))
                return bot->GetNPCIfCanInteractWith(blade->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK) ?
                    Tactic::SpellClick(blade) : Tactic::Move(blade->GetPosition());

        if (Creature* boss = instance->GetCreature(Mannoroth))
            if (bot->IsValidAttackTarget(boss))
                return Tactic::Focus(boss);
    }
    else if (!bot->IsInCombat())
        return FollowParty(ai, instance);

    return {};
}
}
