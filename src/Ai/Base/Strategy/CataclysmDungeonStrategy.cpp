/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "GenericSpellActions.h"
#include "Group.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Spell.h"

namespace CataclysmDungeons
{
namespace
{
uint8 Roles(Player* bot)
{
    Group* group = bot->GetGroup();
    if (group && group->isLFGGroup())
        return group->GetLfgRoles(bot->GetGUID()) & (lfg::PLAYER_ROLE_TANK | lfg::PLAYER_ROLE_HEALER | lfg::PLAYER_ROLE_DAMAGE);

    return 0;
}

bool MovingToSafety(Player* bot, AiObjectContext* context)
{
    return bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE &&
           AI_VALUE(LastMovement&, "last movement").priority == MovementPriority::MOVEMENT_FORCED;
}

Tactic ChooseTactic(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (!bot->IsAlive() || !bot->IsInWorld() || !bot->GetGroup() || !bot->FindMap() ||
        bot->GetMap()->IsHeroic() || bot->IsBeingTeleported() || bot->GetVehicle())
        return {};

    switch (bot->GetMapId())
    {
        case 657:
            return VortexPinnacle(ai);
        case 725:
            return Stonecore(bot);
        default:
            return {};
    }
}

class EncounterMultiplier : public Multiplier
{
public:
    explicit EncounterMultiplier(PlayerbotAI* ai) : Multiplier(ai, "cataclysm mechanics") {}

    float GetValue(Action* action) override
    {
        if (dynamic_cast<EncounterAction*>(action))
            return 1.0f;

        auto* trigger = dynamic_cast<EncounterTrigger*>(context->GetTrigger("cataclysm encounter"));
        if (!trigger)
            return 1.0f;

        Tactic const& tactic = trigger->GetTactic();
        std::string const name = action->getName();
        if (tactic.response == Response::Focus && (name == "dps assist" || name == "tank assist"))
            return 0.0f;

        // Reaching a target, facing it, or stopping to cast on the way back
        // can cancel a point move before the bot has left the damage area.
        bool escaping = MovingToSafety(bot, context) || tactic.response == Response::Move;
        if (escaping && (name == "set facing" || dynamic_cast<CastSpellAction*>(action)))
            return 0.0f;

        if (escaping || tactic.response == Response::Hold)
            if ((dynamic_cast<MovementAction*>(action) && !dynamic_cast<AttackAction*>(action)) ||
                name == "charge" || name == "intercept" || name == "feral charge - cat" || name == "shadowstep")
                return 0.0f;

        return 1.0f;
    }
};
}

bool IsTank(Player* bot)
{
    if (uint8 roles = Roles(bot))
        return roles & lfg::PLAYER_ROLE_TANK;

    return PlayerbotAI::IsTank(bot);
}

bool IsHealer(Player* bot)
{
    if (uint8 roles = Roles(bot))
        return roles & lfg::PLAYER_ROLE_HEALER;

    return PlayerbotAI::IsHeal(bot);
}

uint32 Casting(Unit* unit)
{
    for (CurrentSpellTypes slot : { CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL })
        if (Spell* spell = unit->GetCurrentSpell(slot))
            return spell->GetSpellInfo()->Id;

    return 0;
}

Creature* FindEnemy(Player* bot, uint32 entry, float range)
{
    Creature* nearest = nullptr;
    std::vector<Creature*> targets;
    bot->GetCreatureListWithEntryInGrid(targets, entry, range);
    for (Creature* target : targets)
        if (target->IsAlive() && target->IsInCombat() && bot->IsValidAttackTarget(target) && bot->IsWithinLOSInMap(target))
            if (float distance = bot->GetDistance(target); distance < range)
            {
                nearest = target;
                range = distance;
            }

    return nearest;
}

Tactic Tactic::Focus(Unit* target)
{
    return { Response::Focus, {}, target->GetGUID() };
}

Tactic Tactic::SpellClick(Creature* npc)
{
    return { Response::SpellClick, {}, npc->GetGUID() };
}

Tactic PositionAt(Player* bot, Position const& dest, float tolerance)
{
    if (bot->GetExactDist2d(dest) <= tolerance)
        return Tactic::Hold();

    float x = dest.GetPositionX();
    float y = dest.GetPositionY();
    float z = dest.GetPositionZ();
    float floor = bot->GetMapHeight(x, y, z + 3.0f, true, 12.0f);
    if (!std::isfinite(floor) || std::abs(floor - z) > 7.0f || !bot->IsWithinLOS(x, y, floor + 1.0f))
        return {};

    return Tactic::Move({ x, y, floor });
}

void AddHazards(Player* bot, std::vector<Hazard>& hazards, uint32 entry, float radius)
{
    std::vector<Creature*> effects;
    bot->GetCreatureListWithEntryInGrid(effects, entry, radius + 16.0f);
    for (Creature* effect : effects)
        if (effect->IsAlive() && std::abs(effect->GetPositionZ() - bot->GetPositionZ()) < 7.0f)
            hazards.push_back({ effect->GetPosition(), radius });
}

Tactic Avoid(Player* bot, std::vector<Hazard> const& hazards)
{
    auto safe = [&](Position const& pos)
    {
        for (Hazard const& hazard : hazards)
            if (pos.GetExactDist2d(hazard.center) < hazard.radius)
                return false;

        return true;
    };

    if (safe(*bot))
    {
        // Don't step straight back into a pool to reach an enemy standing in it.
        if (Unit* victim = bot->GetVictim())
            if (!safe(*victim) && bot->IsWithinMeleeRange(victim))
                return Tactic::Hold();

        return {};
    }

    // Find the shortest exit that clears overlapping effects. Reject ledges,
    // other floors and destinations through walls before asking for a path.
    for (float distance = 3.0f; distance <= 24.0f; distance += 2.0f)
        for (uint8 i = 0; i < 16; ++i)
        {
            float angle = bot->GetOrientation() + i * float(M_PI) / 8.0f;
            float x = bot->GetPositionX() + distance * std::cos(angle);
            float y = bot->GetPositionY() + distance * std::sin(angle);
            float z = bot->GetPositionZ();
            if (!safe({ x, y, z }))
                continue;

            float floor = bot->GetMapHeight(x, y, z + 3.0f, true, 10.0f);
            if (std::isfinite(floor) && std::abs(floor - z) <= 4.0f && bot->IsWithinLOS(x, y, floor + 1.0f))
                return Tactic::Move({ x, y, floor });
        }

    return {};
}

bool EncounterTrigger::IsActive()
{
    _tactic = ChooseTactic(botAI);
    switch (_tactic.response)
    {
        case Response::Focus:
            return bot->GetVictim() == nullptr || bot->GetVictim()->GetGUID() != _tactic.target;
        case Response::SpellClick:
            return true;
        case Response::Move:
            if (!botAI->CanMove() || botAI->HasStrategy("stay", BOT_STATE_COMBAT))
            {
                _tactic = {};
                return false;
            }
            return !MovingToSafety(bot, context);
        default:
            return false;
    }
}

bool EncounterAction::Execute(Event /*event*/)
{
    Tactic tactic = ChooseTactic(botAI);
    switch (tactic.response)
    {
        case Response::Focus:
            return Attack(botAI->GetUnit(tactic.target));
        case Response::SpellClick:
            if (Creature* npc = bot->GetNPCIfCanInteractWith(tactic.target, UNIT_NPC_FLAG_SPELLCLICK))
                return npc->HandleSpellClick(bot);
            return false;
        case Response::Move:
        {
            if (MovingToSafety(bot, context) || !botAI->CanMove() || botAI->HasStrategy("stay", BOT_STATE_COMBAT))
                return false;

            if (bot->IsNonMeleeSpellCast(false))
                botAI->InterruptSpell();

            // A finished dodge must not delay a second, different mechanic.
            LastMovement& last = AI_VALUE(LastMovement&, "last movement");
            if (last.priority == MovementPriority::MOVEMENT_FORCED)
                last.clear();

            return MoveTo(bot->GetMapId(), tactic.point.GetPositionX(), tactic.point.GetPositionY(), tactic.point.GetPositionZ(),
                          false, false, false, true, MovementPriority::MOVEMENT_FORCED);
        }
        default:
            return false;
    }
}
}

void CataclysmDungeonStrategy::InitTriggers(std::vector<TriggerNode*>& triggers)
{
    triggers.push_back(new TriggerNode("cataclysm encounter", { NextAction("handle cataclysm encounter", ACTION_RAID) }));
}

void CataclysmDungeonStrategy::InitMultipliers(std::vector<Multiplier*>& multipliers)
{
    multipliers.push_back(new CataclysmDungeons::EncounterMultiplier(botAI));
}
