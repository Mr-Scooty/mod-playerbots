/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "BlackrockCavernsStrategy.h"

#include "Group.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "SpellMgr.h"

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
