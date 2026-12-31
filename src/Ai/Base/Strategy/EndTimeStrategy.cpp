/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "DynamicObject.h"
#include "GameObject.h"
#include "GameObjectAI.h"
#include "GossipDef.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "ScriptedGossip.h"
#include <array>
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
// Keep these in sync with ETDataTypes in the core.
enum Encounter
{
    Baine,
    Jaina,
    Sylvanas,
    Tyrande,
    Murozond,
    FirstEcho = 10,
    SecondEcho,
    ShadowGauntlet
};

enum Spells
{
    Magma           = 101619,
    CarryTotem      = 107837,
    ThrowTotem      = 101603,
    FrostboltVolley = 101810,
    Calling         = 100686,
    Stardust        = 102173,
    DistortionBomb  = 101984,
    RewindTime      = 101591
};

enum Creatures
{
    RupturedGround = 54566,
    Totem          = 54434,
    Flarecore      = 54446,
    FrostBlade     = 54494,
    BlightedArrows = 54403,
    RisenGhoul     = 54191,
    Moonlight      = 54508
};

// Menu entries are indexed by the selected Echo and its place in the route.
// The area alone does not identify the correct menu action.
uint8 TransitOption(InstanceScript* instance, uint32 destination)
{
    if (destination == 5796)
        return 0;

    constexpr uint32 areas[] = { 5792, 5793, 5790, 5794 };
    constexpr uint8 options[] = { 4, 3, 1, 2 };
    uint32 first = instance->GetData(FirstEcho);
    uint32 second = instance->GetData(SecondEcho);
    if (first > Tyrande || second > Tyrande)
        return 0xFF;
    if (destination == areas[first])
        return options[first];
    if (instance->GetBossState(first) == DONE)
    {
        if (destination == areas[second])
            return options[second] + 4;
        if (destination == 5795 && instance->GetBossState(second) == DONE)
            return 9;
    }
    return 0xFF;
}

Tactic FollowThroughTime(PlayerbotAI* ai, InstanceScript* instance)
{
    Player* bot = ai->GetBot();
    Player* leader = ai->GetMaster();
    if (!leader || !ai->HasRealPlayerMaster() || !leader->IsInWorld() || !leader->IsAlive() ||
        leader->GetMap() != bot->GetMap() || leader->GetGroup() != bot->GetGroup() || leader->IsBeingTeleported() ||
        bot->GetAreaId() == leader->GetAreaId() || bot->GetExactDist2d(leader) < 200.0f ||
        ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return {};

    uint8 action = TransitOption(instance, leader->GetAreaId());
    if (action == 0xFF)
        return {};

    GameObject* nearest = nullptr;
    float range = 260.0f;
    for (uint32 entry = 209437; entry <= 209443; ++entry)
        if (GameObject* go = bot->FindNearestGameObject(entry, range))
            if (go->GetAreaId() == bot->GetAreaId())
            {
                nearest = go;
                range = bot->GetExactDist(go);
            }

    if (!nearest)
        return {};
    if (!bot->GetGameObjectIfCanInteractWith(nearest->GetGUID()))
        return Tactic::Move(nearest->GetPosition());

    // Reserve zero for ordinary UseObject, including other dungeons.
    return { Response::UseObject, {}, nearest->GetGUID(), 0, false, uint8(action + 1) };
}

Tactic FightBaine(Player* bot, Creature* boss)
{
    if (bot->HasAura(CarryTotem))
        return { Response::Cast, boss->GetPosition(), {}, ThrowTotem };

    if (bot->HasAura(Magma) || bot->GetPositionZ() < 130.75f)
    {
        GameObject* platform = nullptr;
        float range = 110.0f;
        for (uint32 entry : { 209670, 209693, 209694, 209695 })
            if (GameObject* go = bot->FindNearestGameObject(entry, range))
                if (go->GetDestructibleState() != GO_DESTRUCTIBLE_DESTROYED)
                {
                    platform = go;
                    range = bot->GetExactDist2d(go);
                }

        if (platform)
        {
            Position ledge = platform->GetPosition();
            ledge.m_positionZ = 132.3f;
            return Tactic::Dodge(ledge);
        }
    }

    if (!IsTank(bot) && !IsHealer(bot))
        if (Creature* totem = bot->FindNearestCreature(Totem, 22.0f))
            if (totem->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK))
            {
                if (bot->GetNPCIfCanInteractWith(totem->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
                    return Tactic::SpellClick(totem);
                return Tactic::Move(totem->GetPosition());
            }

    return {};
}

Tactic FightJaina(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, FrostBlade, 5.0f);
    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    if (Casting(boss) == FrostboltVolley)
        if (Tactic interrupt = Interrupt(ai, boss); interrupt.response != Response::None)
            return interrupt;

    if (!IsHealer(bot) && bot->GetHealthPct() > 60.0f)
        if (Creature* ember = bot->FindNearestCreature(Flarecore, 30.0f))
            if (bot->GetExactDist2d(ember) > 1.0f && ClearApproach(*bot, *ember, hazards))
                return Tactic::Dodge(ember->GetPosition());
    return {};
}

Tactic FightSylvanas(Player* bot, Creature* boss)
{
    if (!boss->HasAura(Calling))
    {
        std::vector<Hazard> hazards;
        AddHazards(bot, hazards, BlightedArrows, 4.5f);
        return Avoid(bot, hazards);
    }

    // Use the eight angular slots so that the party agrees on a target,
    // even when the bots are on opposite sides of Sylvanas.
    Position const center = { 3840.03f, 914.043f, 56.02f };
    std::array<Creature*, 8> ring{};
    std::vector<Creature*> ghouls;
    bot->GetCreatureListWithEntryInGrid(ghouls, RisenGhoul, 100.0f);
    bool active = false;
    for (Creature* ghoul : ghouls)
    {
        if (!ghoul->IsAlive())
            continue;

        uint8 slot = uint8(std::lround(center.GetAngle(ghoul) / float(M_PI_4))) % ring.size();
        ring[slot] = ghoul;
        active = true;
    }

    if (!active)
        return {};

    for (uint8 i = 0; i < ring.size(); ++i)
        if (!ring[i])
        {
            // Sacrifice has an 11-yard radius. Run through the broken link,
            // then suppress ordinary follow/chase until the channel ends.
            float angle = i * float(M_PI_4);
            Position exit = { center.GetPositionX() + 18.f * std::cos(angle),
                              center.GetPositionY() + 18.f * std::sin(angle), center.GetPositionZ() };
            if (bot->GetExactDist2d(center) > 14.f && !bot->HasAura(101258))
                return Tactic::Hold();
            return TakeCover(bot, exit);
        }

    if (!IsHealer(bot) && bot->IsValidAttackTarget(ring.front()))
        return Tactic::Focus(ring.front());
    return {};
}

Tactic FightTyrande(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    // Moonlance, its three split missiles and the two orbiting Eyes.
    for (uint32 entry : { 54574, 54580, 54581, 54582, 54594, 54597 })
        AddHazards(bot, hazards, entry, 5.0f);

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;
    if (Casting(boss) == Stardust)
        return Interrupt(ai, boss);
    return {};
}

Tactic FightMurozond(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    if (bot->HasAura(RewindTime) || boss->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE))
        return {};

    std::vector<Hazard> hazards;
    for (DynamicObject* bomb : boss->GetDynObjects(DistortionBomb))
        hazards.push_back({ bomb->GetPosition(), 9.0f });

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    // Both the breath in front and the tail sweep behind hit non-tanks.
    if (boss->GetVictim() && boss->GetVictim() != bot && bot->GetExactDist2d(boss) < 24.f &&
        (boss->HasInArc(float(M_PI_2), bot) || !boss->HasInArc(3.f * float(M_PI_2), bot)))
    {
        for (float side : { 1.f, -1.f })
        {
            float angle = boss->GetOrientation() + side * float(M_PI_2);
            float range = PlayerbotAI::IsRanged(bot) ? 19.f : 7.f;
            Position flank = { boss->GetPositionX() + range * std::cos(angle),
                               boss->GetPositionY() + range * std::sin(angle), bot->GetPositionZ() };
            if (ClearApproach(*bot, flank, hazards))
                return TakeCover(bot, flank);
        }
    }

    if (IsTank(bot))
        return TankCooldown(ai, bot->GetHealthPct() < 40.0f);
    return {};
}
}

bool UseTimeTransit(Player* bot, GameObject* device, uint8 option)
{
    bool endTime = bot->GetMapId() == 938 && device->GetEntry() >= 209437 && device->GetEntry() <= 209443;
    bool well = bot->GetMapId() == 939 && device->GetEntry() >= 209997 && device->GetEntry() <= 210000;
    if ((!endTime && !well) || bot->IsInCombat() || !option)
        return false;

    // Select only an offered destination and let the instance perform the
    // teleport, including the map event that starts the destination sequence.
    bot->PlayerTalkClass->ClearMenus();
    device->Use(bot);
    GossipMenu const& menu = bot->PlayerTalkClass->GetGossipMenu();
    if (menu.GetMenuId() != (well ? 13326 : 13321))
        return false;

    for (auto const& item : menu.GetMenuItems())
        if (bot->PlayerTalkClass->GetGossipOptionAction(item.first) == GOSSIP_ACTION_INFO_DEF + uint32(option - 1))
            return device->AI()->GossipSelect(bot, menu.GetMenuId(), item.first);

    return false;
}

Tactic HandleEndTime(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (!bot->IsInCombat())
        if (Tactic use = FollowThroughTime(ai, instance); use.response != Response::None)
            return use;

    if (instance->GetData(ShadowGauntlet) == IN_PROGRESS && IsTank(bot))
        if (Creature* pool = bot->FindNearestCreature(Moonlight, 100.0f))
            if (pool->IsVisible())
                return PositionAt(bot, pool->GetPosition(), 4.0f);

    for (uint32 encounter = Baine; encounter <= Murozond; ++encounter)
    {
        if (instance->GetBossState(encounter) != IN_PROGRESS)
            continue;
        Creature* boss = instance->GetCreature(encounter);
        if (!boss || !boss->IsAlive() || !bot->IsWithinDistInMap(boss, 115.f))
            continue;

        switch (encounter)
        {
            case Baine:    return FightBaine(bot, boss);
            case Jaina:    return FightJaina(ai, boss);
            case Sylvanas: return FightSylvanas(bot, boss);
            case Tyrande:  return FightTyrande(ai, boss);
            case Murozond: return FightMurozond(ai, boss);
            default:       break;
        }
    }

    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, RupturedGround, 4.0f);
    return Avoid(bot, hazards);
}
}
