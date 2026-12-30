/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "BlackrockCavernsStrategy.h"

#include "CataclysmDungeonStrategy.h"
#include "Creature.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "SpellAuras.h"
#include "SpellMgr.h"
#include "WorldSession.h"
#include <algorithm>

namespace
{
constexpr uint32 BlackrockCaverns = 645;
constexpr uint32 KarshSteelbender = 39698;
constexpr uint32 QuicksilverArmor = 75842;
constexpr uint32 SuperheatedArmor = 75846;
Position const MoltenStream = { 237.2951f, 784.7761f, 95.99241f };
constexpr float StreamRadius = 5.0f;

Unit* GetTankedKarsh(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Group* group = bot->GetGroup();
    if (!group || !bot->FindMap() || bot->GetMapId() != BlackrockCaverns ||
        ai->HasStrategy("stay", BOT_STATE_COMBAT))
        return nullptr;

    // Keep moving if the tank briefly targets an add. Only the player
    // Karsh is actually chasing can steer him through the stream.
    Unit* boss = nullptr;
    for (Unit* attacker : bot->getAttackers())
        if (attacker->GetEntry() == KarshSteelbender && attacker->IsAlive())
        {
            boss = attacker;
            break;
        }

    if (!boss)
        return nullptr;

    uint8 roles = group->isLFGGroup() ? group->GetLfgRoles(bot->GetGUID()) : 0;
    if (roles & (lfg::PLAYER_ROLE_TANK | lfg::PLAYER_ROLE_DAMAGE | lfg::PLAYER_ROLE_HEALER))
        return (roles & lfg::PLAYER_ROLE_TANK) ? boss : nullptr;

    return PlayerbotAI::IsTank(bot) ? boss : nullptr;
}

bool IsCrossing(Player* tank, AiObjectContext* context)
{
    return tank->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE &&
           AI_VALUE(LastMovement&, "last movement").priority == MovementPriority::MOVEMENT_FORCED;
}

bool NeedsMove(Player* tank, Unit* boss)
{
    if (boss->HasAura(QuicksilverArmor))
        return true;

    // If the pull was interrupted, finish taking him out of the fire.
    return boss->HasAura(sSpellMgr->GetSpellIdForDifficulty(SuperheatedArmor, boss)) &&
           boss->IsInDist2d(&MoltenStream, StreamRadius) &&
           tank->IsInDist2d(&MoltenStream, StreamRadius + tank->GetCombatReach() + boss->GetCombatReach() + 1.0f);
}

class KarshMovementMultiplier : public Multiplier
{
public:
    explicit KarshMovementMultiplier(PlayerbotAI* ai) : Multiplier(ai, "karsh movement") {}

    float GetValue(Action* action) override
    {
        std::string const name = action->getName();
        if (name != "tank face" && name != "reach melee" && name != "charge" && name != "pull back" &&
            name != "set facing" && name != "tank assist")
            return 1.0f;

        // Don't turn the tank back towards Karsh halfway through a pass.
        if (GetTankedKarsh(botAI) && (name == "tank face" || IsCrossing(bot, context)))
            return 0.0f;

        return 1.0f;
    }
};
}

void BlackrockCavernsStrategy::InitTriggers(std::vector<TriggerNode*>& triggers)
{
    triggers.push_back(new TriggerNode("karsh armor", { NextAction("position karsh", ACTION_RAID) }));
}

void BlackrockCavernsStrategy::InitMultipliers(std::vector<Multiplier*>& multipliers)
{
    multipliers.push_back(new KarshMovementMultiplier(botAI));
}

bool KarshArmorTrigger::IsActive()
{
    Unit* boss = GetTankedKarsh(botAI);
    return boss && !IsCrossing(bot, context) && NeedsMove(bot, boss) && botAI->CanMove();
}

bool PositionKarshAction::Execute(Event /*event*/)
{
    Unit* boss = GetTankedKarsh(botAI);
    if (!boss || IsCrossing(bot, context) || !NeedsMove(bot, boss))
        return false;

    // Move across the fountain in one pass. Leave room for both combat
    // reaches so Karsh stops beyond the stream. Hold until his armor cools.
    float angle = boss->HasAura(QuicksilverArmor) ? boss->GetAngle(&MoltenStream) : MoltenStream.GetAngle(bot);
    float radius = StreamRadius + bot->GetCombatReach() + boss->GetCombatReach() + 3.0f;
    float x = MoltenStream.GetPositionX() + std::cos(angle) * radius;
    float y = MoltenStream.GetPositionY() + std::sin(angle) * radius;
    return MoveTo(BlackrockCaverns, x, y, MoltenStream.GetPositionZ(), false, false, false, true,
                  MovementPriority::MOVEMENT_FORCED);
}

namespace CataclysmDungeons
{
namespace
{
enum BlackrockEncounters
{
    Romogg = 0,
    Corla  = 1
};

enum BlackrockCreatures
{
    EvolvedZealot = 39987,
    Quake         = 40401,
    ChainsOfWoe   = 40447,
    Zealot        = 50284
};

enum BlackrockSpells
{
    BurrowVisual = 75379,
    Skullcracker = 75543,
    NetherBeam   = 75706,
    DarkCommand  = 75823,
    ShadowStrike = 82362,
    Evolution    = 87378
};

Tactic BlockBeam(Player* bot, Creature* boss)
{
    // Keep assignments stable across movement and brief fears. Ranged
    // players and healers can still do their job while blocking a beam.
    std::vector<Player*> blockers;
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (ally->IsAlive() && ally->GetSession()->IsBot() && !IsTank(ally) &&
                ally->IsWithinDistInMap(boss, 70.0f))
                blockers.push_back(ally);

    std::stable_partition(blockers.begin(), blockers.end(), [](Player* ally)
    {
        return IsHealer(ally) || PlayerbotAI::IsRanged(ally, true);
    });
    auto index = std::find(blockers.begin(), blockers.end(), bot);
    if (index == blockers.end())
        return {};

    std::vector<Creature*> zealots;
    boss->GetCreatureListWithEntryInGrid(zealots, Zealot, 50.0f);
    std::size_t slot = index - blockers.begin();
    if (slot >= zealots.size())
        return {};

    std::sort(zealots.begin(), zealots.end(), [](Creature* a, Creature* b)
    {
        return a->GetPositionX() < b->GetPositionX();
    });
    Creature* zealot = zealots[slot];
    if (!zealot->HasAura(NetherBeam))
        return {};

    // The spell searches a narrow cone directly behind the kneeling
    // zealot. Step out early enough to let our 15-second debuff expire.
    float angle = zealot->GetOrientation();
    Position intercept{ zealot->GetPositionX() - 5.0f * std::cos(angle),
        zealot->GetPositionY() - 5.0f * std::sin(angle), zealot->GetPositionZ() };
    Aura const* stacks = bot->GetAura(Evolution);
    if (stacks && stacks->GetStackAmount() >= 82)
    {
        if (bot->GetExactDist2d(intercept) > 2.0f)
            return IsHealer(bot) || PlayerbotAI::IsRanged(bot, true) ? Tactic::Hold() : Tactic{};

        Position clear{ intercept.GetPositionX() + 3.0f * std::sin(angle),
            intercept.GetPositionY() - 3.0f * std::cos(angle), intercept.GetPositionZ() };
        return TakeCover(bot, clear, 0.5f);
    }

    return TakeCover(bot, intercept, 0.3f);
}
}

Tactic HeroicBlackrockCaverns(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (instance->GetBossState(Romogg) == IN_PROGRESS)
    {
        Creature* boss = instance->GetCreature(Romogg);
        if (!boss)
            return {};

        if (Creature* chain = bot->FindNearestCreature(ChainsOfWoe, 40.0f))
            if (bot->IsValidAttackTarget(chain))
                return Tactic::Focus(chain);

        if (Casting(boss) == Skullcracker)
        {
            if (bot->GetExactDist2d(boss) >= 16.0f)
                return Tactic::Hold();

            return Avoid(bot, { { boss->GetPosition(), 16.0f } });
        }

        // The Quake summon outlives the ground rupture. Once Burrow
        // Visual has triggered, melee can safely return to this spot.
        std::vector<Hazard> hazards;
        std::vector<Creature*> cracks;
        bot->GetCreatureListWithEntryInGrid(cracks, Quake, 20.0f);
        for (Creature* crack : cracks)
            if (EncounterAura(crack, BurrowVisual))
                hazards.push_back({ crack->GetPosition(), 4.0f });
        return Avoid(bot, hazards);
    }

    if (instance->GetBossState(Corla) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Corla))
        {
            if (Casting(boss) == DarkCommand)
                if (Tactic kick = Interrupt(ai, boss); kick.response != Response::None)
                    return kick;

            Creature* evolved = FindEnemy(bot, EvolvedZealot, 45.0f);
            if (evolved && Casting(evolved) == ShadowStrike)
                if (Tactic kick = Interrupt(ai, evolved); kick.response != Response::None)
                    return kick;

            if (IsHealer(bot))
                for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
                    if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
                        if (ally->IsAlive() && EncounterAura(ally, DarkCommand))
                            if (Tactic dispel = DispelAlly(ai, ally); dispel.response != Response::None)
                                return dispel;

            if (!IsTank(bot))
                if (Tactic block = BlockBeam(bot, boss); block.response != Response::None)
                    return block;

            if (evolved && !IsHealer(bot))
                return Tactic::Focus(evolved);
        }

    return {};
}
}
