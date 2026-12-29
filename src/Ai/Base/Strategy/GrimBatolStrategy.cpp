/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Spell.h"
#include "SpellHistory.h"
#include "Vehicle.h"
#include "WorldSession.h"

namespace CataclysmDungeons
{
namespace
{
// Instance slots in grim_batol.h.
enum GrimBatolData
{
    Umbriss  = 0,
    Throngus = 1,
    Drahga   = 2,
    Erudax   = 3,
    Valiona  = 6
};

enum GrimBatolCreatures
{
    BatteredRedDrake       = 39294,
    TroggDweller           = 39450,
    Net                    = 42570
};

enum GrimBatolSpells
{
    EngulfingFlames        = 74039,
    Captured               = 79377
};

Position const Roost = { -443.0f, -360.0f, 268.5f };
Position const Landing = { -452.22f, -357.59f, 267.9f };

bool BombingTarget(Creature* target)
{
    // Only the entrance run's placed troggs and Twilight packs give credit.
    // This also excludes neutral actors, summoned adds, bosses and the nets.
    switch (target->GetEntry())
    {
        case TroggDweller:
        case 39381: case 39405: case 39414: case 39415: case 39626:
        case 39854: case 39855: case 39870: case 39873: case 39890:
        case 39909: case 39954: case 39956: case 39962: case 40167:
        case 40268: case 40270: case 40272: case 40273: case 40290:
        case 40291: case 40306: case 40448: case 41073:
            return target->GetSpawnId() && target->IsAlive();
        default:
            return false;
    }
}

Tactic Bombard(PlayerbotAI* ai, Creature* drake)
{
    if (drake->GetVehicleKit()->GetPassenger(0) != ai->GetBot() || drake->GetSpellHistory()->HasCooldown(EngulfingFlames))
        return Tactic::Hold();

    Player* quester = ai->GetMaster();
    if (!quester || !quester->IsInMap(drake))
        quester = ai->GetBot();

    bool needTroggs = quester->GetReqKillOrCastCurrentCount(28852, 51182) < 30;
    bool needMinions = quester->GetReqKillOrCastCurrentCount(28852, 51184) < 15;
    std::vector<Creature*> targets;
    drake->GetCreatureListWithEntryInGrid(targets, 0, 96.0f);
    targets.erase(std::remove_if(targets.begin(), targets.end(), [drake](Creature* target)
    {
        return !BombingTarget(target) || drake->GetExactDist(target) > 96.0f || !drake->IsValidAttackTarget(target);
    }), targets.end());

    // Aim a normal vehicle cast at a cluster. Favor wounded mobs and the
    // group's unfinished objective to avoid leaving several packs half dead.
    float best = 0.0f;
    Creature* aim = nullptr;
    for (Creature* target : targets)
    {
        float score = 0.0f;
        for (Creature* nearby : targets)
            if (target->GetExactDist(nearby) < 9.8f)
            {
                float weight = nearby->GetEntry() == TroggDweller ? (needTroggs ? 1.0f : 0.2f) : (needMinions ? 1.3f : 0.2f);
                score += weight * (1.0f + (100.0f - nearby->GetHealthPct()) * 0.007f);
            }

        if (score > best && drake->IsWithinLOSInMap(target))
        {
            best = score;
            aim = target;
        }
    }

    if (!aim)
        return Tactic::Hold();

    return { Response::VehicleCast, aim->GetPosition(), drake->GetGUID(), EngulfingFlames };
}

Tactic AtRoost(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (bot->GetExactDist2d(Roost) > 55.0f)
        return {};

    // Passenger ejection leaves the last few yards of the fall to the client.
    if (bot->GetExactDist2d(Landing) < 12.0f && bot->GetPositionZ() > Landing.GetPositionZ() + 1.0f && bot->GetPositionZ() < 282.0f)
    {
        if (bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
            return Tactic::Hold();
        if (bot->HasUnitMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR))
            return { Response::Land, {}, {} };
    }

    if (std::abs(bot->GetPositionZ() - Roost.GetPositionZ()) > 6.0f || ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return {};

    Player* leader = ai->GetMaster();
    if (!leader)
        leader = ai->GetGroupLeader();

    if (!leader || leader == bot || !leader->IsInMap(bot) || !bot->IsInPartyWith(leader) ||
        !leader->IsAlive() || leader->GetSession()->IsBot())
        return {};

    Unit* mount = leader->GetVehicleBase();
    bool flying = mount && mount->GetEntry() == BatteredRedDrake;
    if (!flying && leader->GetExactDist2d(Roost) > 50.0f)
        return {};

    // Reserve empty seats in party order so several bots don't converge on
    // the same drake. Recompute the order when another character boards.
    uint32 slot = 0;
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
    {
        if (member.guid == bot->GetGUID())
            break;

        if (Player* other = bot->GetMap()->GetPlayer(member.guid))
            if (other->IsAlive() && other->GetSession()->IsBot() && !other->GetVehicle() && other->GetExactDist(Roost) < 55.0f)
                ++slot;
    }

    std::vector<Creature*> drakes;
    bot->GetCreatureListWithEntryInGrid(drakes, BatteredRedDrake, 90.0f);
    drakes.erase(std::remove_if(drakes.begin(), drakes.end(), [](Creature* drake)
    {
        return !drake->IsAlive() || drake->HasAura(Captured) || !drake->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) ||
            !drake->GetVehicleKit() || !drake->GetVehicleKit()->HasEmptySeat(0);
    }), drakes.end());

    auto order = [](Creature* a, Creature* b) { return a->GetGUID() < b->GetGUID(); };
    if (flying && slot < drakes.size())
    {
        std::sort(drakes.begin(), drakes.end(), order);
        Creature* ride = drakes[slot];
        if (bot->GetNPCIfCanInteractWith(ride->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
            return Tactic::SpellClick(ride);

        return PositionAt(bot, *ride);
    }

    // Help free the drakes only once the party has chosen to use them.
    if (flying || !drakes.empty() || (leader->GetVictim() && leader->GetVictim()->GetEntry() == Net))
    {
        std::vector<Creature*> nets;
        bot->GetCreatureListWithEntryInGrid(nets, Net, 90.0f);
        nets.erase(std::remove_if(nets.begin(), nets.end(), [bot](Creature* net)
        {
            return !net->IsAlive() || !bot->IsValidAttackTarget(net) || !bot->IsWithinLOSInMap(net);
        }), nets.end());
        if (!nets.empty())
        {
            std::sort(nets.begin(), nets.end(), order);
            Creature* net = nets[slot % nets.size()];
            float reach = PlayerbotAI::IsRanged(bot) ? 24.0f : 2.0f;
            if (bot->GetDistance(net) > reach)
                if (Tactic close = PositionAt(bot, *net); close.response == Response::Move)
                    return close;

            return Tactic::Focus(net);
        }
    }

    // With no seat available, don't try to follow an airborne leader on foot.
    return flying && !bot->IsInCombat() ? Tactic::Hold() : Tactic{};
}

}

Tactic GrimBatol(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (Creature* drake = bot->GetVehicleCreatureBase())
        return drake->GetEntry() == BatteredRedDrake ? Bombard(ai, drake) : Tactic::Hold();

    return AtRoost(ai);
}
}
