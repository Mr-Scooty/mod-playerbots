/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "CheckMountStateAction.h"
#include "GameObject.h"
#include "GameTime.h"
#include "GenericSpellActions.h"
#include "Group.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MovementTypedefs.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellMgr.h"
#include "Vehicle.h"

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

using DungeonHandler = Tactic (*)(PlayerbotAI*);

DungeonHandler GetDungeonHandler(Player* bot)
{
    // A manually selected strategy can outlive the instance.
    if (!bot->FindMap() || bot->GetMap()->IsHeroic())
        return nullptr;

    switch (bot->GetMapId())
    {
        case 644:
            return HallsOfOrigination;
        case 657:
            return VortexPinnacle;
        case 670:
            return GrimBatol;
        case 725:
            return Stonecore;
        case 755:
            return LostCityOfTheTolvir;
        default:
            return nullptr;
    }
}

Tactic ChooseTactic(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (!bot->IsAlive() || !bot->IsInWorld() || !bot->GetGroup() || bot->IsBeingTeleported() ||
        (bot->GetVehicle() && bot->GetMapId() != 755 && bot->GetMapId() != 670))
        return {};

    DungeonHandler handler = GetDungeonHandler(bot);
    if (!handler)
        return {};

    // A tank can take several swings before the pull changes the active
    // strategy. Prepare for the first hit while the party is still forming.
    if (!bot->IsInCombat() && !bot->IsMounted() && !bot->GetVehicle() && !bot->IsInFlight() && IsTank(bot))
    {
        uint32 stance = 0;
        switch (bot->getClass())
        {
            case CLASS_WARRIOR:      stance = 71;    break; // Defensive Stance
            case CLASS_DRUID:        stance = 5487;  break; // Bear Form
            case CLASS_PALADIN:      stance = 25780; break; // Righteous Fury
            case CLASS_DEATH_KNIGHT: stance = 48263; break; // Blood Presence
            default: break;
        }
        if (stance && !bot->HasAura(stance))
            if (Tactic prepare = CastAvailable(ai, bot, { stance }); prepare.response != Response::None)
                return prepare;
    }

    return handler(ai);
}

// A priest can spend half a mana bar shielding the entire group after
// incidental damage. In a five-player fight the raid-wide HoT rotation
// has the same problem. Leave those casts for actual incoming damage.
bool SaveHealingMana(Player* bot, CastSpellAction* cast)
{
    std::string const spell = cast->getSpell();
    if (spell == "wild growth")
    {
        uint8 wounded = 0;
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
            if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
                if (ally->IsAlive() && ally->HealthBelowPct(90) && bot->IsWithinDistInMap(ally, 40.0f))
                    if (++wounded >= 2)
                        return false;
        return true;
    }

    if (spell == "rejuvenation" || spell == "renew" || spell == "power word: shield" || spell == "prayer of mending")
        if (Unit* target = cast->GetTarget())
            if (Player* player = target->ToPlayer())
                return !IsTank(player) && player->getAttackers().empty() && player->HealthAbovePct(70) &&
                       !player->HasAuraType(SPELL_AURA_PERIODIC_DAMAGE);

    return false;
}

class EncounterMultiplier : public Multiplier
{
public:
    explicit EncounterMultiplier(PlayerbotAI* ai) : Multiplier(ai, "cataclysm mechanics") {}

    float GetValue(Action* action) override
    {
        if (dynamic_cast<EncounterAction*>(action) || !GetDungeonHandler(bot))
            return 1.0f;

        auto* trigger = dynamic_cast<EncounterTrigger*>(context->GetTrigger("cataclysm encounter"));
        if (!trigger)
            return 1.0f;

        Tactic const& tactic = trigger->GetTactic();
        // Facing and attack actions can replace the spline in mid-air.
        if (tactic.response == Response::VehicleCast || tactic.response == Response::Land ||
            (tactic.response == Response::Hold &&
             (bot->GetVehicle() || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)))
            return 0.0f;

        if (sPlayerbotAIConfig.autoSaveMana && (bot->getClass() == CLASS_PRIEST || bot->getClass() == CLASS_DRUID) &&
            bot->IsInCombat() && bot->GetGroup() && IsHealer(bot))
            if (auto* cast = dynamic_cast<CastSpellAction*>(action))
                if (SaveHealingMana(bot, cast))
                    return 0.0f;

        std::string const name = action->getName();
        if (tactic.response == Response::Focus && (name == "dps assist" || name == "tank assist"))
            return 0.0f;

        // Reaching a target, facing it, or stopping to cast on the way back
        // can cancel a point move before the bot has left the damage area.
        bool escaping = MovingToSafety(bot, context) || tactic.response == Response::Move ||
                        tactic.response == Response::Jump || tactic.response == Response::TurnAway;
        if (escaping && (name == "set facing" || dynamic_cast<CastSpellAction*>(action)))
            return 0.0f;

        if (escaping || tactic.response == Response::Hold)
            if ((dynamic_cast<MovementAction*>(action) && !dynamic_cast<AttackAction*>(action)) ||
                name == "charge" || name == "intercept" || name == "feral charge - cat" || name == "shadowstep" ||
                name == "blink" || name == "disengage" || name == "heroic leap")
                return 0.0f;

        return 1.0f;
    }
};
}

bool ShouldInterruptCast(PlayerbotAI* ai)
{
    if (!ai->GetBot()->GetMap()->IsDungeon() || !ai->HasStrategy("cataclysm dungeons", BOT_STATE_COMBAT) ||
        ai->HasStrategy("stay", BOT_STATE_COMBAT) || !ai->CanMove())
        return false;

    // A cast can last longer than the warning for a cone or a ground effect.
    // Never cancel it for routine positioning, target switches or dispels.
    Tactic tactic = ChooseTactic(ai);
    return tactic.interruptCast || tactic.response == Response::Jump || tactic.response == Response::TurnAway;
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

Tactic Tactic::UseObject(GameObject* object)
{
    return { Response::UseObject, {}, object->GetGUID() };
}

Tactic Tactic::TurnAway(Unit* caster)
{
    return { Response::TurnAway, {}, caster->GetGUID() };
}

Tactic CastAvailable(PlayerbotAI* ai, Unit* target, std::initializer_list<uint32> spells)
{
    Player* bot = ai->GetBot();
    for (uint32 id : spells)
    {
        if (!bot->HasSpell(id))
            continue;

        // CanCastSpell also accepts out-of-range casts and skips their cost.
        // Don't let a distant melee interrupt or snare block the approach.
        SpellInfo const* info = sSpellMgr->GetSpellInfo(id);
        if (!info || !info->RangeEntry)
            continue;
        if (info->RangeEntry->Flags & SPELL_RANGE_MELEE)
        {
            if (!bot->IsWithinMeleeRange(target))
                continue;
        }
        else if (!bot->IsWithinCombatRange(target, bot->GetSpellMaxRangeForTarget(target, info)))
            continue;

        if (info->PowerType < MAX_POWERS && bot->GetPower(Powers(info->PowerType)) < info->CalcPowerCost(bot, info->GetSchoolMask()))
            continue;

        if (ai->CanCastSpell(id, target))
            return { Response::Cast, {}, target->GetGUID(), id };
    }

    return {};
}

Tactic DispelAlly(PlayerbotAI* ai, Player* target)
{
    // A priest can always dispel magic on themselves. Removing a harmful
    // magic effect on an ally requires the appropriate talent or passive.
    Player* bot = ai->GetBot();
    switch (bot->getClass())
    {
        case CLASS_PRIEST:
            if (bot == target || bot->HasAura(33167)) // Absolution
                return CastAvailable(ai, target, { 527 });
            break;
        case CLASS_DRUID:
            if (bot->HasAura(88423)) // Nature's Cure
                return CastAvailable(ai, target, { 2782 });
            break;
        case CLASS_PALADIN:
            if (bot->HasAura(53551)) // Sacred Cleansing
                return CastAvailable(ai, target, { 4987 });
            break;
        case CLASS_SHAMAN:
            if (bot->HasAura(77130)) // Improved Cleanse Spirit
                return CastAvailable(ai, target, { 51886 });
            break;
        default:
            break;
    }

    return {};
}

Tactic DispelBossAura(PlayerbotAI* ai, Creature* boss, std::initializer_list<uint32> auras,
    std::vector<Hazard> const& hazards)
{
    Player* bot = ai->GetBot();
    for (uint32 id : auras)
    {
        Aura const* aura = boss->GetAura(id);
        if (!aura || !bot->IsValidAttackTarget(boss))
            continue;

        // Tranquilizing Shot cannot fire in melee. Large bosses such as
        // Lockmaw can put a hunter inside that limit even at 14 yards.
        if (bot->HasSpell(19801) && boss->GetVictim() != bot && bot->IsWithinMeleeRange(boss))
        {
            std::vector<Hazard> avoid = hazards;
            avoid.push_back({ boss->GetPosition(), bot->GetMeleeRange(boss) + 2.0f });
            return Avoid(bot, avoid);
        }

        SpellInfo const* info = aura->GetSpellInfo();
        Tactic dispel;
        if (info->Dispel == DISPEL_ENRAGE)
            dispel = CastAvailable(ai, boss, { 19801, 2908, 5938 }); // Tranquilizing Shot, Soothe, Shiv
        else if (info->Dispel == DISPEL_MAGIC)
        {
            // Mages can steal Elementium Bulwark, but none of the Veil of Sky ranks.
            if (!info->HasAttribute(SPELL_ATTR4_CANNOT_BE_STOLEN) && bot->HasSpell(30449))
                dispel = CastAvailable(ai, boss, { 30449 });
            else
                dispel = CastAvailable(ai, boss, { 370, 527, 19801 }); // Purge, Dispel Magic, Tranquilizing Shot
        }

        if (dispel.response != Response::None)
            return dispel;
    }

    return {};
}

Tactic Interrupt(PlayerbotAI* ai, Unit* caster)
{
    Player* bot = ai->GetBot();
    Spell* cast = caster->GetCurrentSpell(CURRENT_GENERIC_SPELL);
    if (!cast)
        cast = caster->GetCurrentSpell(CURRENT_CHANNELED_SPELL);
    if (!cast || !cast->GetSpellInfo()->CanBeInterrupted(caster) || !bot->IsValidAttackTarget(caster))
        return {};

    // Skull Bash has different entries for Bear and Cat Form.
    return CastAvailable(ai, caster, { 6552, 1766, 47528, 96231, 57994, 2139, 34490, 80964, 80965 });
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

Tactic TakeCover(Player* bot, Position const& dest, float tolerance)
{
    Tactic tactic = PositionAt(bot, dest, tolerance);
    if (tactic.response == Response::Move)
        return Tactic::Dodge(tactic.point);

    return tactic;
}

void AddHazards(Player* bot, std::vector<Hazard>& hazards, uint32 entry, float radius)
{
    std::vector<Creature*> effects;
    bot->GetCreatureListWithEntryInGrid(effects, entry, radius + 16.0f);
    for (Creature* effect : effects)
        if (effect->IsAlive() && std::abs(effect->GetPositionZ() - bot->GetPositionZ()) < 7.0f)
            hazards.push_back({ effect->GetPosition(), radius });
}

Tactic Avoid(Player* bot, std::vector<Hazard> const& hazards, Position const* center, float radius, float heightTolerance)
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
            if ((center && center->GetExactDist2d(x, y) > radius) || !safe({ x, y, z }))
                continue;

            float floor = bot->GetMapHeight(x, y, z + 3.0f, true, 10.0f);
            if (center && heightTolerance > 0.0f && std::abs(floor - center->GetPositionZ()) > heightTolerance)
                continue;

            if (std::isfinite(floor) && std::abs(floor - z) <= 4.0f && bot->IsWithinLOS(x, y, floor + 1.0f))
                return Tactic::Dodge({ x, y, floor });
        }

    return {};
}

// Find the nearer side of the cone. Keep the bot on the same floor and
// check both flanks, since one can be blocked by a cave-in or a wall.
Tactic StepAside(Player* bot, Creature* source, float arc, float range, std::vector<Hazard> const& hazards, float maxRadius)
{
    float distance = bot->GetExactDist2d(source);
    // The core also hits targets inside the caster's immediate boundary,
    // even at its back. Leave a little room for the end of the path.
    if (distance > range + 1.0f || (distance > 3.0f && !source->HasInArc(arc + 0.2f, bot)))
        return {};

    float side = std::sin(source->GetRelativeAngle(bot)) >= 0 ? 1.0f : -1.0f;
    for (float offset : { 0.35f, 0.8f, 1.4f })
        for (float sign : { side, -side })
        {
            float angle = source->GetOrientation() + sign * (arc / 2.0f + offset);
            float radius = std::clamp(distance * 0.85f, offset < 1.0f ? 4.5f : 8.0f, maxRadius);
            Position pos = { source->GetPositionX() + radius * std::cos(angle),
                             source->GetPositionY() + radius * std::sin(angle), source->GetPositionZ() };
            if (std::any_of(hazards.begin(), hazards.end(), [&](Hazard const& h)
                {
                    return pos.GetExactDist2d(h.center) < h.radius;
                }))
                continue;

            if (Tactic move = TakeCover(bot, pos, 0.5f); move.response == Response::Move)
                return move;
        }

    return {};
}

void EncounterTrigger::WarnOfGroundImpact(ObjectGuid caster, Position const& dest, Milliseconds delay)
{
    _impactCaster = caster;
    _impact = dest;
    _impactTime = GameTime::GetGameTimeSteadyPoint() + delay;
}

Position const* EncounterTrigger::PendingGroundImpact(ObjectGuid caster) const
{
    return caster == _impactCaster && GameTime::GetGameTimeSteadyPoint() < _impactTime ? &_impact : nullptr;
}

bool EncounterTrigger::IsActive()
{
    _tactic = ChooseTactic(botAI);
    switch (_tactic.response)
    {
        case Response::Focus:
            // A melee swing can already be in progress before AttackAction
            // has set the AI target and switched to the combat strategy.
            return botAI->GetState() != BOT_STATE_COMBAT || !bot->GetVictim() ||
                   bot->GetVictim()->GetGUID() != _tactic.target || AI_VALUE(Unit*, "current target") != bot->GetVictim();
        case Response::TurnAway:
        case Response::UseObject:
        case Response::Cast:
        case Response::SpellClick:
        case Response::VehicleCast:
        case Response::Land:
            return true;
        case Response::Jump:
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
        case Response::UseObject:
            if (GameObject* object = bot->GetGameObjectIfCanInteractWith(tactic.target))
                if (!object->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_IN_USE | GO_FLAG_NOT_SELECTABLE | GO_FLAG_LOCKED))
                {
                    object->Use(bot);
                    return true;
                }
            return false;
        case Response::TurnAway:
            if (Unit* caster = botAI->GetUnit(tactic.target))
            {
                if (bot->IsNonMeleeSpellCast(false))
                    botAI->InterruptSpell();
                bot->StopMoving();
                if (bot->HasInArc(float(M_PI), caster))
                    bot->SetFacingTo(caster->GetAngle(bot), true);
                return true;
            }
            return false;
        case Response::Cast:
            if (Unit* caster = botAI->GetUnit(tactic.target))
                return botAI->CastSpell(tactic.spellId, caster);
            return false;
        case Response::Jump:
        {
            if (!botAI->CanMove() || botAI->HasStrategy("stay", BOT_STATE_COMBAT) ||
                bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
                return false;

            float drop = bot->GetPositionZ() - tactic.point.GetPositionZ();
            if (drop < -0.5f || drop > 28.0f || bot->GetExactDist2d(tactic.point) > 17.0f || bot->GetExactDist(tactic.point) < 0.1f)
                return false;

            if (bot->IsNonMeleeSpellCast(false))
                botAI->InterruptSpell();
            bot->GetMotionMaster()->Clear();
            // The spline speed is measured along the 3-D chord. Compute the
            // flight time for a normal jump under the server's gravity.
            constexpr float jumpSpeed = 7.0f;
            float time = (jumpSpeed + std::sqrt(jumpSpeed * jumpSpeed + 2.0f * Movement::gravity * drop)) / Movement::gravity;
            bot->GetMotionMaster()->MoveJumpWithGravity(tactic.point, bot->GetExactDist(tactic.point) / time, Movement::gravity);
            return true;
        }
        case Response::VehicleCast:
            if (Creature* mount = bot->GetVehicleCreatureBase())
                if (mount->GetGUID() == tactic.target && mount->GetVehicleKit()->GetPassenger(0) == bot && mount->HasSpell(tactic.spellId))
                    return mount->CastSpell(tactic.point, tactic.spellId) == SPELL_CAST_OK;
            return false;
        case Response::Land:
            CheckMountStateAction::CompleteDismount(bot);
            return true;
        case Response::SpellClick:
            if (Creature* npc = bot->GetNPCIfCanInteractWith(tactic.target, UNIT_NPC_FLAG_SPELLCLICK))
            {
                // Do not resume the old approach to the boarding point on arrival.
                bot->GetMotionMaster()->Clear();
                bot->StopMoving();
                AI_VALUE(LastMovement&, "last movement").clear();
                return npc->HandleSpellClick(bot);
            }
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
