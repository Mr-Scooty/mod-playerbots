/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"

namespace CataclysmDungeons
{
namespace
{
enum ZulAmanEncounters
{
    Akilzon,
    Nalorakk,
    Janalai,
    Halazzi,
    Malacrass,
    Daakara
};

enum ZulAmanCreatures
{
    Kidnapper       = 52638,
    HatcherLeft     = 23818,
    HatcherRight    = 24504,
    FireBomb        = 23920,
    WaterTotem      = 52755,
    LightningTotem  = 24224,
    Alyson          = 24240,
    Slither         = 24242,
    Gazakroth       = 24244,
    Darkheart       = 24246,
    HealingWard     = 23757,
    ProtectiveWard  = 23822,
    AmaniLynx       = 52839,
    PillarOfFire    = 24187,
    FeatherVortex   = 24136
};

enum ZulAmanSpells
{
    ElectricalStorm = 43648,
    Surge           = 42402,
    FlameBreath     = 43140,
    FlashHeal       = 43575,
    Whirlwind       = 17207,
    CreepingParalysis = 43095
};

// Hatchers, totems and the Kidnapper can be passive and have no combat target.
Creature* FindAdd(Player* bot, uint32 entry)
{
    Creature* add = bot->FindNearestCreature(entry, 45.0f, true);
    return add && bot->IsValidAttackTarget(add) && bot->IsWithinLOSInMap(add) ? add : nullptr;
}

Tactic HandleEagle(Player* bot)
{
    // Use the lifted player's actual position. The safe area is measured
    // horizontally and the group must move to the floor underneath them.
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (ally->IsAlive() && EncounterAura(ally, ElectricalStorm))
                return TakeCover(bot, { ally->GetPositionX(), ally->GetPositionY(), bot->GetPositionZ() }, 15.0f);

    if (!IsTank(bot) && !IsHealer(bot) && PlayerbotAI::IsRanged(bot))
        if (Creature* bird = FindAdd(bot, Kidnapper))
            return Tactic::Focus(bird);

    return {};
}

Tactic HandleDragonhawk(Player* bot, Creature* boss)
{
    Position const platform = { -34.72f, 1149.69f, 19.0f };
    std::vector<Hazard> bombs;
    AddHazards(bot, bombs, FireBomb, 5.5f);
    if (!bombs.empty())
    {
        Tactic dodge = Avoid(bot, bombs, &platform, 23.0f, 4.0f);
        return dodge.response == Response::None ? Tactic::Hold() : dodge;
    }

    if (Casting(boss) == FlameBreath)
        return StepAside(bot, boss, float(M_PI) / 4.0f, 28.0f);

    // Leave one side hatching so the whole room doesn't wake up at 35%.
    if (!IsTank(bot) && !IsHealer(bot) && PlayerbotAI::IsRanged(bot))
        if (Creature* left = FindAdd(bot, HatcherLeft))
            if (FindAdd(bot, HatcherRight))
                return Tactic::Focus(left);

    return {};
}

Tactic HandleDaakara(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    Position const center = { 120.17f, 706.47f, 45.19f };
    std::vector<Hazard> hazards;
    if (boss->GetVictim() != bot && (Casting(boss) == Whirlwind || EncounterAura(boss, Whirlwind)))
        hazards.push_back({ boss->GetPosition(), 9.0f });
    AddHazards(bot, hazards, FeatherVortex, 5.0f);
    AddHazards(bot, hazards, PillarOfFire, 5.0f);
    if (Tactic avoid = Avoid(bot, hazards, &center, 10.0f, 4.0f); avoid.response != Response::None)
        return avoid;

    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (ally->IsAlive() && EncounterAura(ally, CreepingParalysis))
                if (Tactic dispel = DispelAlly(ai, ally); dispel.response != Response::None)
                    return dispel;

    if (!IsTank(bot) && !IsHealer(bot))
        for (uint32 entry : { LightningTotem, AmaniLynx })
            if (Creature* add = FindAdd(bot, entry))
                return Tactic::Focus(add);

    return {};
}
}

Tactic ZulAman(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || !bot->IsInCombat())
        return {};

    if (instance->GetBossState(Akilzon) == IN_PROGRESS)
        return HandleEagle(bot);

    if (instance->GetBossState(Nalorakk) == IN_PROGRESS)
    {
        // The single tank keeps both forms. The previous Surge target
        // steps in so another member is farthest for the next charge.
        if (Creature* boss = instance->GetCreature(Nalorakk))
            if (!IsTank(bot) && EncounterAura(bot, Surge))
                return PositionAt(bot, boss->GetPosition(), 4.0f);
        return {};
    }

    if (instance->GetBossState(Janalai) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Janalai))
            return HandleDragonhawk(bot, boss);

    if (instance->GetBossState(Halazzi) == IN_PROGRESS)
    {
        if (IsTank(bot))
        {
            std::vector<Hazard> healing;
            AddHazards(bot, healing, WaterTotem, 12.0f);
            return Avoid(bot, healing);
        }
        if (!IsHealer(bot))
            if (Creature* totem = FindAdd(bot, LightningTotem))
                return Tactic::Focus(totem);
    }

    if (instance->GetBossState(Malacrass) == IN_PROGRESS)
        for (uint32 entry : { Alyson, Darkheart, Gazakroth, Slither })
            if (Creature* add = FindEnemy(bot, entry, 45.0f))
            {
                if (Casting(add) == FlashHeal)
                    if (Tactic interrupt = Interrupt(ai, add); interrupt.response != Response::None)
                        return interrupt;
                if (!IsTank(bot) && !IsHealer(bot))
                    return Tactic::Focus(add);
            }

    if (instance->GetBossState(Daakara) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Daakara))
            return HandleDaakara(ai, boss);

    if (!IsTank(bot) && !IsHealer(bot))
        for (uint32 entry : { ProtectiveWard, HealingWard })
            if (Creature* ward = FindAdd(bot, entry))
                return Tactic::Focus(ward);

    return {};
}
}
