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
#include "WorldSession.h"
#include <algorithm>
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
enum DeadminesEncounters
{
    Glubtok,
    Helix,
    FoeReaper,
    Ripsnarl,
    Cookie,
    Vanessa,
    NightmareStage = 15
};

enum DeadminesCreatures
{
    FireWallLeft      = 48976,
    FireWallCenter    = 49041,
    FireWallRight     = 49042,
    LumberingOaf      = 47297,
    StickyBomb        = 47314,
    HarvestTarget     = 47468,
    MoltenSlag        = 49229,
    Vapor             = 47714,
    MagmaTrap         = 49454,
    SteamValve        = 49457,
    Rope              = 49550,
    EnragedWorgen     = 49532,
    JamesHarrington   = 49539,
    DefiasBloodWizard = 49854,
    DefiasShadowguard = 49852
};

enum DeadminesSpells
{
    FireWall     = 91398,
    ChestBomb    = 88352,
    Overdrive    = 88481,
    Harvest      = 88497,
    RottenFood   = 95513,
    FieryBlaze   = 93484
};

Tactic OpenValve(Player* bot)
{
    std::vector<Creature*> valves;
    bot->GetCreatureListWithEntryInGrid(valves, SteamValve, 25.0f);
    for (Creature* valve : valves)
        if (!valve->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_NOT_SELECTABLE) &&
            bot->GetNPCIfCanInteractWith(valve->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
            return Tactic::SpellClick(valve);

    return Tactic::Hold();
}

Tactic GrabRope(Player* bot)
{
    std::vector<Creature*> ropes;
    bot->GetCreatureListWithEntryInGrid(ropes, Rope, 65.0f);
    ropes.erase(std::remove_if(ropes.begin(), ropes.end(), [](Creature* rope)
    {
        return !rope->IsAlive() || !rope->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK);
    }), ropes.end());

    if (ropes.empty())
        return {};

    // Reserve the closest ropes for the players first. Recompute from
    // the remaining passengers and free seats if someone boards early.
    for (bool bots : { false, true })
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* ally = bot->GetMap()->GetPlayer(member.guid);
            if (!ally || !ally->IsAlive() || ally->GetVehicle() || ally->GetSession()->IsBot() != bots)
                continue;

            auto nearest = std::min_element(ropes.begin(), ropes.end(), [ally](Creature* a, Creature* b)
            {
                return ally->GetExactDistSq(a) < ally->GetExactDistSq(b);
            });

            if (nearest == ropes.end())
                return {};

            Creature* rope = *nearest;
            if (ally == bot)
            {
                if (bot->GetNPCIfCanInteractWith(rope->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
                    return Tactic::SpellClick(rope);

                // Approach from inside the deck. The rope hangs over the rail.
                Position dest = rope->GetPosition();
                dest.m_positionY += 2.0f;
                return Tactic::Dodge(dest);
            }
            ropes.erase(nearest);
        }

    return {};
}

Tactic AvoidHelix(Player* bot)
{
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, StickyBomb, 4.0f);
    bool carrying = bot->HasAura(ChestBomb);
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (bot != ally && ally->IsAlive() && (carrying || ally->HasAura(ChestBomb)))
                hazards.push_back({ ally->GetPosition(), 7.0f });

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    if (!IsHealer(bot))
        if (Creature* oaf = FindEnemy(bot, LumberingOaf, 60.0f))
            return Tactic::Focus(oaf);
    return {};
}

Tactic HandleReaper(Player* bot, Creature* boss)
{
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, HarvestTarget, 12.0f);
    AddHazards(bot, hazards, MoltenSlag, 11.0f);
    if (Casting(boss) == Overdrive || boss->HasAura(Overdrive) || boss->HasAura(Harvest))
        hazards.push_back({ boss->GetPosition(), 12.0f });

    return Avoid(bot, hazards);
}

Tactic FocusAdd(Player* bot, std::initializer_list<uint32> entries)
{
    if (!IsHealer(bot))
        for (uint32 entry : entries)
            if (Creature* add = FindEnemy(bot, entry, 55.0f))
                return Tactic::Focus(add);
    return {};
}
}

Tactic Deadmines(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (Unit* vehicle = bot->GetVehicleBase())
        return vehicle->GetEntry() == MagmaTrap ? OpenValve(bot) : Tactic::Hold();

    if (instance->GetBossState(Glubtok) == IN_PROGRESS)
    {
        std::vector<Hazard> hazards;
        for (uint32 entry : { FireWallLeft, FireWallCenter, FireWallRight })
        {
            std::vector<Creature*> flames;
            bot->GetCreatureListWithEntryInGrid(flames, entry, 18.0f);
            for (Creature* flame : flames)
                if (flame->HasAura(FireWall) || Casting(flame) == FireWall)
                    hazards.push_back({ flame->GetPosition(), 6.0f });
        }
        return Avoid(bot, hazards);
    }

    if (instance->GetBossState(Helix) == IN_PROGRESS)
        return AvoidHelix(bot);

    if (instance->GetBossState(FoeReaper) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(FoeReaper))
            return HandleReaper(bot, boss);

    if (instance->GetBossState(Ripsnarl) == IN_PROGRESS && !IsTank(bot))
        return FocusAdd(bot, { Vapor });

    if (instance->GetBossState(Cookie) == IN_PROGRESS)
    {
        std::vector<Hazard> hazards;
        std::vector<Creature*> nearby;
        bot->GetCreatureListWithEntryInGrid(nearby, 0, 15.0f);
        for (Creature* food : nearby)
            if (food->HasAura(RottenFood))
                hazards.push_back({ food->GetPosition(), 4.0f });
        return Avoid(bot, hazards);
    }

    if (instance->GetData(NightmareStage) == 8) // Save the Harrington family
        return FocusAdd(bot, { EnragedWorgen, JamesHarrington });

    if (instance->GetBossState(Vanessa) == IN_PROGRESS)
    {
        if (Tactic rope = GrabRope(bot); rope.response != Response::None)
            return rope;

        if (Creature* boss = instance->GetCreature(Vanessa))
        {
            // Some fires stay lit between the two rope swings. Leave
            // these first, even if the boss has already started her speech.
            bool const exploding = !boss->HealthAbovePct(1);
            std::vector<Hazard> hazards;
            std::vector<Creature*> nearby;
            bot->GetCreatureListWithEntryInGrid(nearby, 0, exploding ? 30.0f : 16.0f);
            for (Creature* flame : nearby)
                if (flame->HasAura(FieryBlaze) && std::abs(flame->GetPositionZ() - bot->GetPositionZ()) < 7.0f)
                    hazards.push_back({ flame->GetPosition(), 6.0f });

            Tactic dodge = Avoid(bot, hazards, boss, 23.0f, 2.5f);
            if (dodge.response == Response::Move || (!exploding && dodge.response == Response::Hold))
                return dodge;

            // Powder Explosion (96283) is instant after Vanessa's last lines.
            // Clear its ten-yard radius during the speech and stay on deck.
            if (exploding)
            {
                hazards.push_back({ boss->GetPosition(), 13.0f });
                Tactic retreat = Avoid(bot, hazards, boss, 23.0f, 2.5f);
                return retreat.response == Response::Move ? retreat : Tactic::Hold();
            }
        }

        if (!IsTank(bot))
            return FocusAdd(bot, { DefiasBloodWizard, DefiasShadowguard });
    }
    return {};
}
}
