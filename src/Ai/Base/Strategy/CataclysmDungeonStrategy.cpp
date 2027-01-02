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
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MovementTypedefs.h"
#include "Pet.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellHistory.h"
#include "SpellMgr.h"
#include "Vehicle.h"
#include <algorithm>

namespace CataclysmDungeons
{
namespace
{
uint8 Roles(Player* bot)
{
    Group* group = bot->GetGroup();
    if (group && (group->isLFGGroup() || (group->isRaidGroup() &&
        (bot->GetMapId() == 754 || bot->GetMapId() == 669 || bot->GetMapId() == 671 || bot->GetMapId() == 720))))
        return group->GetLfgRoles(bot->GetGUID()) & (lfg::PLAYER_ROLE_TANK | lfg::PLAYER_ROLE_HEALER | lfg::PLAYER_ROLE_DAMAGE);

    return 0;
}

bool MovingToSafety(Player* bot, AiObjectContext* context, Tactic const& tactic)
{
    if (bot->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
        return false;

    // A new raid hazard supersedes a previous kite.
    // Let the current move finish if it already goes to the safe spot.
    LastMovement& last = AI_VALUE(LastMovement&, "last movement");
    return last.priority == MovementPriority::MOVEMENT_FORCED &&
        ((bot->GetMapId() != 669 && bot->GetMapId() != 671 && bot->GetMapId() != 720) || !tactic.interruptCast ||
         last.lastMoveShort.GetExactDist2d(tactic.point) < 2.0f);
}

using DungeonHandler = Tactic (*)(PlayerbotAI*);

DungeonHandler GetDungeonHandler(Player* bot)
{
    // A manually selected strategy can outlive the instance.
    if (!bot->FindMap())
        return nullptr;

    switch (bot->GetMapId())
    {
        case 33:
            return bot->GetMap()->IsHeroic() ? ShadowfangKeep : nullptr;
        case 36:
            return bot->GetMap()->IsHeroic() ? Deadmines : nullptr;
        case 568:
            return bot->GetMap()->IsHeroic() ? ZulAman : nullptr;
        case 643:
            return bot->GetMap()->IsHeroic() ? ThroneOfTheTides : nullptr;
        case 644:
            return HallsOfOrigination;
        case 645:
            return bot->GetMap()->IsHeroic() ? HeroicBlackrockCaverns : nullptr;
        case 657:
            return VortexPinnacle;
        case 670:
            return GrimBatol;
        case 725:
            return Stonecore;
        case 669:
            if (!bot->GetMap()->IsHeroic())
                if (InstanceScript* raid = bot->GetInstanceScript())
                {
                    if (raid->GetBossState(0) == IN_PROGRESS)
                        return HandleMagmaw;
                    if (raid->GetBossState(1) == IN_PROGRESS)
                        return HandleOmnotron;
                    if (raid->GetBossState(2) == IN_PROGRESS ||
                        (!bot->IsInCombat() && bot->HasAura(82705) && raid->GetBossState(2) != DONE))
                        return HandleChimaeron;
                    if (raid->GetBossState(3) == IN_PROGRESS)
                        return HandleAtramedes;
                    if (raid->GetBossState(4) == IN_PROGRESS)
                        return HandleMaloriak;
                    if (raid->GetBossState(5) == IN_PROGRESS)
                        return HandleNefarian;
                    // Onyxia has woken. Line up on the balcony and
                    // follow the player's drop before combat begins.
                    if (Creature* onyxia = raid->GetCreature(33))
                        if (onyxia->HasAura(81516))
                            return HandleNefarian;
                }
            return nullptr;
        case 671:
            if (!bot->GetMap()->IsHeroic())
                if (InstanceScript* raid = bot->GetInstanceScript())
                {
                    if (raid->GetBossState(3) == IN_PROGRESS)
                        return HandleChogall;
                    if (raid->GetBossState(2) == IN_PROGRESS)
                        return HandleAscendantCouncil;
                    if (raid->GetBossState(1) == IN_PROGRESS)
                        return HandleValionaTheralion;
                    if (raid->GetBossState(0) == IN_PROGRESS ||
                        (!bot->IsInCombat() && raid->GetBossState(0) == NOT_STARTED && bot->IsInDist2d(-320.0f, -665.0f, 65.0f)))
                        return HandleHalfus;
                }
            return nullptr;
        case 720:
            if (!bot->GetMap()->IsHeroic())
                if (InstanceScript* raid = bot->GetInstanceScript())
                {
                    if (raid->GetBossState(0) == IN_PROGRESS)
                        return HandleBethtilac;
                    if (raid->GetBossState(1) == IN_PROGRESS)
                        return HandleLordRhyolith;
                    if (raid->GetBossState(2) == IN_PROGRESS)
                        return HandleShannox;
                    if (raid->GetBossState(3) == IN_PROGRESS)
                        return HandleAlysrazor;
                }
            return nullptr;
        case 754:
            return bot->GetMap()->IsHeroic() ? nullptr : HandleFourWinds;
        case 755:
            return LostCityOfTheTolvir;
        case 859:
            return bot->GetMap()->IsHeroic() ? ZulGurub : nullptr;
        case 938:
            return bot->GetMap()->IsHeroic() ? HandleEndTime : nullptr;
        case 939:
            return bot->GetMap()->IsHeroic() ? HandleWellOfEternity : nullptr;
        case 940:
            return bot->GetMap()->IsHeroic() ? HandleHourOfTwilight : nullptr;
        default:
            return nullptr;
    }
}

Tactic MaintainLifebloom(PlayerbotAI* ai, Player* tank)
{
    Aura const* bloom = tank->GetAura(33763, ai->GetBot()->GetGUID());
    if (!bloom || bloom->GetStackAmount() < 3 || bloom->GetDuration() < 3000)
        return CastAvailable(ai, tank, { 33763 });

    return {};
}

Tactic PowerInfusion(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (bot->HasAura(10060) || bot->HasAura(80353) || bot->HasAura(2825) || bot->HasAura(32182))
        return {};

    return CastAvailable(ai, bot, { 10060 });
}

bool HasTankCooldown(Player* tank)
{
    return tank->HasAura(871) || tank->HasAura(2565) || tank->HasAura(498) || tank->HasAura(86659) ||
           tank->HasAura(48792) || tank->HasAura(55233) || tank->HasAura(22812) || tank->HasAura(61336) ||
           tank->HasAura(33206) || tank->HasAura(47788) || tank->HasAura(6940);
}

Tactic MaintainParty(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    bool druid = bot->getClass() == CLASS_DRUID;
    bool priest = bot->getClass() == CLASS_PRIEST;
    if (!druid && !priest && bot->getClass() != CLASS_PALADIN)
        return {};

    Player* tank = nullptr;
    Player* lowest = nullptr;
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
    {
        Player* player = bot->GetMap()->GetPlayer(member.guid);
        if (!player || !player->IsAlive() || !bot->IsWithinDistInMap(player, 40.0f))
            continue;
        if (IsTank(player))
            tank = player;
        if (!lowest || player->GetHealthPct() < lowest->GetHealthPct())
            lowest = player;
    }

    // Let the normal emergency priorities take over on a critical wound.
    if (!lowest || lowest->HealthBelowPct(45))
        return {};

    if (druid)
        return tank && !tank->getAttackers().empty() ? MaintainLifebloom(ai, tank) : Tactic{};

    if (priest)
    {
        if (!tank || tank->getAttackers().empty() || !tank->HealthBelowPct(80))
            return {};

        // A sustained stream of melee damage calls for efficient direct
        // heals. Keep shields and Flash Heal available for emergencies.
        if (Tactic infusion = PowerInfusion(ai); infusion.response != Response::None)
            return infusion;

        // Rapture refunds most of the cost when the shield breaks.
        // Strength of Soul can clear Weakened Soul before it is ready.
        if (bot->HasAura(47537) && !bot->GetSpellHistory()->HasCooldown(47537) &&
            !tank->HasAura(6788) && !tank->HasAura(17))
            if (Tactic shield = CastAvailable(ai, tank, { 17 }); shield.response != Response::None)
                return shield;

        if (tank->HealthBelowPct(60))
            return CastAvailable(ai, tank, { 47540, 2060, 2050 });
        return CastAvailable(ai, tank, { 47540, 2050 });
    }

    // Holy Light also transfers its entire heal to the Beacon. Use
    // Holy Shock or a full Word of Glory first when they are available.
    if (tank && !tank->HasAura(53563, bot->GetGUID()))
        if (Tactic beacon = CastAvailable(ai, tank, { 53563 }); beacon.response != Response::None)
            return beacon;
    if (lowest->HealthBelowPct(83))
    {
        if (bot->GetPower(POWER_HOLY_POWER) >= 3)
            if (Tactic glory = CastAvailable(ai, lowest, { 85673 }); glory.response != Response::None)
                return glory;
        return CastAvailable(ai, lowest, { 20473, 635 });
    }

    return {};
}

// Cataclysm replaced the separate prayers and greater blessings with
// one spell that chooses a single or group aura on hit. Check the aura
// actually applied, including equivalent effects from another class.
Tactic PrepareParty(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (bot->GetVehicle() || bot->IsMounted() || bot->IsInFlight() || !bot->IsStandState() ||
        bot->IsNonMeleeSpellCast(false) || sPlayerbotAIConfig.autoPartyBuffs != AutoPartyBuffMode::GROUP_OR_RAID)
        return {};

    switch (bot->getClass())
    {
        case CLASS_PRIEST:
            if (!bot->HasAura(79105) && !bot->HasAura(79104) && !bot->HasAura(469) && !bot->HasAura(6307) && !bot->HasAura(90364))
                if (Tactic fortitude = CastAvailable(ai, bot, { 21562 }); fortitude.response != Response::None)
                    return fortitude;
            if (!bot->HasAura(79107) && !bot->HasAura(79106) && !bot->HasAura(19891))
                return CastAvailable(ai, bot, { 27683 });
            break;
        case CLASS_MAGE:
            if (!bot->HasAura(79058) && !bot->HasAura(79057) && !bot->HasAura(79038) && !bot->HasAura(79039))
                return CastAvailable(ai, bot, { 1459 });
            break;
        case CLASS_DRUID:
        case CLASS_PALADIN:
            if (!bot->HasAura(79061) && !bot->HasAura(79060) && !bot->HasAura(79063) && !bot->HasAura(79062) &&
                !bot->HasAura(90363) && !bot->HasAura(79102, bot->GetGUID()) && !bot->HasAura(79101, bot->GetGUID()))
                return CastAvailable(ai, bot, { 1126, 20217 });
            break;
        default:
            break;
    }

    return {};
}

Tactic ChooseTactic(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (!bot->IsAlive() || !bot->IsInWorld() || !bot->GetGroup() || bot->IsBeingTeleported() ||
        (bot->GetVehicle() && bot->GetMapId() != 755 && bot->GetMapId() != 670 && bot->GetMapId() != 36 &&
         bot->GetMapId() != 754 && bot->GetMapId() != 669 && GetDungeonHandler(bot) != HandleBethtilac))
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

    Tactic tactic = handler(ai);
    if (tactic.response != Response::None || bot->GetMapId() == 669 || bot->GetMapId() == 671 || bot->GetMapId() == 720)
        return tactic;
    if (!bot->IsInCombat())
    {
        if (Tactic route = FollowDungeonRoute(ai); route.response != Response::None)
            return route;

        return PrepareParty(ai);
    }

    if (IsHealer(bot))
        return sPlayerbotAIConfig.autoSaveMana ? MaintainParty(ai) : Tactic{};

    // Combat can begin while the group is buffing or following. Until the
    // attack action runs, even a bot swinging at the boss can keep using
    // its out-of-combat rotation. Never initiate an encounter from here.
    if (ai->GetState() == BOT_STATE_NON_COMBAT && !bot->GetVehicle())
        if (InstanceScript* instance = bot->GetInstanceScript())
            for (uint32 slot = 0; slot < instance->GetEncounterCount(); ++slot)
                if (instance->GetBossState(slot) == IN_PROGRESS)
                    if (Creature* boss = instance->GetCreature(slot))
                        if (bot->IsInCombatWith(boss) && bot->IsValidAttackTarget(boss) &&
                            bot->IsWithinDistInMap(boss, 60.0f) && bot->IsWithinLOSInMap(boss))
                            return Tactic::Focus(boss);

    return {};
}

// A priest can spend half a mana bar shielding the entire group after
// incidental damage. In a five-player fight the raid-wide HoT rotation
// has the same problem. Leave those casts for actual incoming damage.
bool SaveHealingMana(Player* bot, CastSpellAction* cast)
{
    std::string const spell = cast->getSpell();
    if ((spell == "shadow word: pain" || spell == "mind blast" || spell == "moonfire") &&
        bot->GetPower(POWER_MANA) < bot->GetMaxPower(POWER_MANA) * 0.6f)
        return true;

    // The default paladin rotation can spend 30% of base mana on
    // Exorcism and 55% on Consecration between heals. Keep free casts.
    if (bot->GetMap()->IsHeroic() && (spell == "exorcism" || spell == "consecration"))
        if (SpellInfo const* info = sSpellMgr->GetSpellInfo(spell == "exorcism" ? 879 : 26573))
            return info->CalcPowerCost(bot, info->GetSchoolMask()) > 0;

    if (spell == "flash of light" && bot->HasSpell(635))
        if (Unit* target = cast->GetTarget())
            return target->HealthAbovePct(50);

    if (spell == "shadowfiend")
        if (Unit* target = cast->GetTarget())
            return target->IsImmunedToDamage(SPELL_SCHOOL_MASK_NORMAL);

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
            {
                bool lowMana = bot->GetPower(POWER_MANA) < bot->GetMaxPower(POWER_MANA) * 0.65f;
                if (spell == "power word: shield" && IsTank(player))
                    return lowMana && player->HealthAbovePct(50) && bot->GetSpellHistory()->HasCooldown(47537);

                int32 threshold = lowMana && (spell == "power word: shield" || spell == "renew") ? 50 : 70;
                return !IsTank(player) && player->getAttackers().empty() && player->HealthAbovePct(threshold) &&
                       !player->HasAuraType(SPELL_AURA_PERIODIC_DAMAGE);
            }

    return false;
}

// Both mage orbs travel up to 100 yards along the caster's facing.
// They can miss the intended victim and acquire a fresh pack behind it.
bool CanLaunchOrb(Player* bot, Unit* target)
{
    if (!target || !bot->IsInCombatWith(target) || !bot->HasInLine(target, 0.0f, 8.0f))
        return false;

    std::vector<Creature*> nearby;
    bot->GetCreatureListWithEntryInGrid(nearby, 0, 110.0f);
    for (Creature* enemy : nearby)
    {
        if (!enemy->IsAlive() || std::abs(enemy->GetPositionZ() - bot->GetPositionZ()) > 12.0f ||
            !bot->HasInLine(enemy, enemy->GetCombatReach(), 10.0f))
            continue;

        if ((!enemy->IsInCombat() || enemy->HasBreakableByDamageCrowdControlAura() || enemy->IsPolymorphed() ||
            enemy->HasAura(51514)) && bot->IsValidAttackTarget(enemy))
            return false;
    }

    return true;
}

class EncounterMultiplier : public Multiplier
{
public:
    explicit EncounterMultiplier(PlayerbotAI* ai) : Multiplier(ai, "cataclysm mechanics") {}

    float GetValue(Action* action) override
    {
        DungeonHandler handler = GetDungeonHandler(bot);
        if (dynamic_cast<EncounterAction*>(action) || !handler)
            return 1.0f;

        auto* trigger = dynamic_cast<EncounterTrigger*>(context->GetTrigger("cataclysm encounter"));
        if (!trigger)
            return 1.0f;

        Tactic const& tactic = trigger->GetTactic();
        // Facing and attack actions can replace the spline in mid-air.
        if (tactic.response == Response::RideWind || tactic.response == Response::VehicleCast || tactic.response == Response::Land ||
            (tactic.response == Response::Hold &&
             (bot->GetVehicle() || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)))
            return 0.0f;

        if (sPlayerbotAIConfig.autoSaveMana && bot->IsInCombat() && bot->GetGroup() && IsHealer(bot))
            if (auto* cast = dynamic_cast<CastSpellAction*>(action))
                if (SaveHealingMana(bot, cast))
                    return 0.0f;

        std::string const name = action->getName();
        // Raid mechanics own positioning, target assignments and the
        // timing of raid haste. Let class rotations keep casting.
        bool const raid = (bot->GetMapId() == 754 || bot->GetMapId() == 669 || bot->GetMapId() == 671 || bot->GetMapId() == 720) &&
                          tactic.response != Response::None;
        if (raid && handler == HandleOmnotron && BlockOmnotronAttack(bot, action))
            return 0.0f;
        if (raid && handler == HandleChimaeron && BlockChimaeronAction(bot, action))
            return 0.0f;
        if (raid && handler == HandleMaloriak && BlockMaloriakAction(action))
            return 0.0f;
        if (raid && handler == HandleNefarian && BlockNefarianAction(bot, action, tactic))
            return 0.0f;
        if (raid && handler == HandleHalfus && BlockHalfusAction(action, tactic))
            return 0.0f;
        if (raid && handler == HandleValionaTheralion && BlockValionaTheralionAction(bot, action, tactic))
            return 0.0f;
        if (raid && handler == HandleAscendantCouncil && BlockCouncilAction(bot, action, tactic))
            return 0.0f;
        if (raid && handler == HandleChogall && BlockChogallAction(bot, action, tactic))
            return 0.0f;
        if (raid && handler == HandleShannox && BlockShannoxAction(bot, action, tactic))
            return 0.0f;
        if (raid && handler == HandleLordRhyolith && BlockRhyolithAction(bot, action, tactic))
            return 0.0f;
        if (raid && handler == HandleBethtilac && BlockBethtilacAction(bot, action, tactic))
            return 0.0f;
        if (raid && handler == HandleAlysrazor && BlockAlysrazorAction(bot, action))
            return 0.0f;
        if (tactic.response == Response::PauseDamage &&
            (dynamic_cast<AttackAction*>(action) || dynamic_cast<CastSpellAction*>(action)))
            return 0.0f;

        if (raid && (name == "bloodlust" || name == "heroism" || name == "time warp" ||
            (dynamic_cast<AttackAction*>(action) && name != "melee")))
            return 0.0f;

        // Leave taunt timing to the encounter's tank assignments.
        if (raid && bot->GetInstanceScript() && (bot->GetMapId() == 669 || bot->GetMapId() == 671 || bot->GetMapId() == 720 ||
            bot->GetInstanceScript()->GetBossState(1) == IN_PROGRESS) &&
            (name == "taunt" || name == "growl" || name == "dark command" || name == "death grip" ||
             name == "righteous defense" || name == "hand of reckoning"))
            return 0.0f;

        if ((name == "flame orb" || name == "frostfire orb") && !CanLaunchOrb(bot, AI_VALUE(Unit*, "current target")))
            return 0.0f;

        // A generic Polymorph on a different add would release the one
        // the encounter explicitly assigned (e.g. the Malignant Trogg).
        if (tactic.response != Response::None && name == "polymorph")
            return 0.0f;

        if (tactic.response == Response::Focus && (name == "dps assist" || name == "tank assist"))
            return 0.0f;

        // Reaching a target, facing it, or stopping to cast on the way back
        // can cancel a point move before the bot has left the damage area.
        bool escaping = MovingToSafety(bot, context, tactic) || tactic.response == Response::Move ||
                        tactic.response == Response::Jump || tactic.response == Response::TurnAway;
        if (escaping && (name == "set facing" || dynamic_cast<CastSpellAction*>(action)))
            return 0.0f;

        if (escaping || raid || tactic.response == Response::Hold)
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

    // Hymn of Hope locks the priest out of healing for up to eight seconds.
    // End the channel early when a tank needs the mana already restored.
    Player* bot = ai->GetBot();
    if (bot->getClass() == CLASS_PRIEST && bot->GetGroup() && IsHealer(bot) && GetDungeonHandler(bot) &&
        bot->GetPower(POWER_MANA) > bot->GetMaxPower(POWER_MANA) / 10)
        if (Spell* spell = bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            if (spell->GetSpellInfo()->Id == 64901)
                for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
                    if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
                        if (ally->IsAlive() && IsTank(ally) && ally->HealthBelowPct(55) && bot->IsWithinDistInMap(ally, 40.0f))
                            return true;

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
            return sSpellMgr->GetSpellIdForDifficulty(spell->GetSpellInfo()->Id, DUNGEON_DIFFICULTY_NORMAL);

    return 0;
}

Aura* EncounterAura(Unit* unit, uint32 spellId)
{
    // Scripted auras can be applied directly with the base spell ID.
    if (Aura* aura = unit->GetAura(spellId))
        return aura;

    uint32 difficultyId = sSpellMgr->GetSpellIdForDifficulty(spellId, unit);
    return difficultyId != spellId ? unit->GetAura(difficultyId) : nullptr;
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

Tactic Tactic::UseObject(GameObject* object, uint32 spellId)
{
    return { Response::UseObject, {}, object->GetGUID(), spellId, spellId != 0 };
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

        // CanCastSpell skips costs. A death knight with no available
        // frost or death rune must keep moving instead of retrying Chains of Ice.
        if (info->PowerType == POWER_RUNE && info->RuneCostID &&
            Spell(bot, info, TRIGGERED_NONE).CheckRuneCost(info->RuneCostID) != SPELL_CAST_OK)
            continue;

        if (ai->CanCastSpell(id, target))
            return { Response::Cast, {}, target->GetGUID(), id };
    }

    return {};
}

Tactic LaunchIceTrap(PlayerbotAI* ai, Unit* target)
{
    Player* bot = ai->GetBot();
    if (bot->getClass() != CLASS_HUNTER || !bot->HasSpell(13809) || bot->GetSpellHistory()->HasCooldown(13809) ||
        bot->GetSpellHistory()->HasCooldown(82941) || !bot->IsWithinDistInMap(target, 38.0f))
        return {};

    if (!bot->HasAura(77769))
        return CastAvailable(ai, bot, { 77769 }); // Trap Launcher

    Position point = target->GetPosition();
    if (ai->CanCastSpell(82941, point.GetPositionX(), point.GetPositionY(), point.GetPositionZ(), false))
        return { Response::Cast, point, {}, 82941 }; // Launched Ice Trap
    return {};
}

Tactic HandleSwarm(PlayerbotAI* ai, uint32 nearby, Player* ally)
{
    Player* bot = ai->GetBot();
    if (IsTank(bot))
    {
        if (ally)
        {
            if (Tactic protect = CastAvailable(ai, ally, { 31789 }); protect.response != Response::None)
                return protect;
            if (nearby >= 3)
                if (Tactic taunt = CastAvailable(ai, bot, { 1161, 5209 }); taunt.response != Response::None)
                    return taunt;
        }
        if (nearby >= 2)
            return CastAvailable(ai, bot, { 6343, 77758, 779, 48721, 26573, 2812 });
        return {};
    }

    if (nearby >= 3)
        return CastAvailable(ai, bot, { 51723, 1449, 48721, 2812 });
    return {};
}

Tactic HealFocusedTarget(PlayerbotAI* ai, Player* tank, bool heavyDamage)
{
    Player* healer = ai->GetBot();
    if (healer->getClass() == CLASS_PALADIN && healer->GetPower(POWER_HOLY_POWER) >= 3)
        if (Tactic glory = CastAvailable(ai, tank, { 85673 }); glory.response != Response::None)
            return glory;

    // Cover accelerated or empowered swings between the tank's own
    // defensives. Reserve emergency heals for the next direct hit.
    if (tank->HealthBelowPct(heavyDamage ? 65 : 40) && !HasTankCooldown(tank))
    {
        if (Tactic protect = CastAvailable(ai, tank, { 47788, 33206 }); protect.response != Response::None)
            return protect;
        if (healer->HealthAbovePct(75) && healer != tank)
            if (Tactic sacrifice = CastAvailable(ai, tank, { 6940 }); sacrifice.response != Response::None)
                return sacrifice;
    }

    if (tank->HealthBelowPct(40))
        if (Tactic quick = CastAvailable(ai, tank, { 633, 18562, 20473, 47540, 61295, 2061, 8936, 8004, 19750 });
            quick.response != Response::None)
            return quick;

    if (healer->getClass() == CLASS_DRUID && tank->HealthAbovePct(55) && IsTank(tank))
        if (Tactic hot = MaintainLifebloom(ai, tank); hot.response != Response::None)
            return hot;

    if (Tactic infusion = PowerInfusion(ai); infusion.response != Response::None)
        return infusion;

    if (Tactic instant = CastAvailable(ai, tank, { 47540, 18562, 20473, 61295 }); instant.response != Response::None)
        return instant;

    if (tank->HealthAbovePct(65) && !heavyDamage)
        if (Tactic small = CastAvailable(ai, tank, { 2050, 635, 331, 50464 }); small.response != Response::None)
            return small;

    return CastAvailable(ai, tank, { 2060, 82326, 77472, 5185, 2050, 635, 331, 50464 });
}

Tactic PartyHaste(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (bot->HasAura(57723) || bot->HasAura(57724) || bot->HasAura(80354) || bot->HasAura(95809))
        return {};

    return CastAvailable(ai, bot, { 2825, 32182, 80353 }); // Bloodlust, Heroism, Time Warp
}

Tactic BurstDamage(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    if (bot->GetVictim() != boss || bot->HasAura(12472) || bot->HasAura(12042) ||
        bot->HasAura(3045) || bot->HasAura(13750))
        return {};

    if (bot->getClass() == CLASS_ROGUE && bot->IsWithinMeleeRange(boss) && bot->GetPower(POWER_ENERGY) < 50)
        return CastAvailable(ai, bot, { 13750 }); // Adrenaline Rush

    if (PlayerbotAI::IsRanged(bot) && bot->IsWithinDistInMap(boss, 35.0f))
        return CastAvailable(ai, bot, { 12472, 12042, 3045 }); // Icy Veins, Arcane Power, Rapid Fire

    return {};
}

Tactic DirectDamage(PlayerbotAI* ai, Creature* target)
{
    // Prioritise the assigned target during a short damage window or a switch.
    Player* bot = ai->GetBot();
    switch (bot->getClass())
    {
        case CLASS_ROGUE:
            if (bot->GetComboTarget() == target->GetGUID() && bot->GetComboPoints() >= 4)
                return CastAvailable(ai, target, { 2098 });
            return CastAvailable(ai, target, { 1329, 1752 });
        case CLASS_WARRIOR:
            return CastAvailable(ai, target, { 23922, 6572, 12294, 23881, 20243 });
        case CLASS_PALADIN:
            return CastAvailable(ai, target, { 53600, 85256, 35395, 20271 });
        case CLASS_MAGE:
            if (bot->HasAura(48108))
                return CastAvailable(ai, target, { 92315 });
            if (bot->GetPower(POWER_MANA) > bot->GetMaxPower(POWER_MANA) * 3 / 4)
                return CastAvailable(ai, target, { 30451 });
            break;
        case CLASS_HUNTER:
            if (bot->GetPower(POWER_FOCUS) >= 50 || bot->HasAura(82926))
                return CastAvailable(ai, target, { 53209, 19434, 3044 });
            return CastAvailable(ai, target, { 56641, 77767 });
        case CLASS_WARLOCK:
            if (!target->HasAura(348, bot->GetGUID()))
                return CastAvailable(ai, target, { 348 });
            return CastAvailable(ai, target, { 17962, 50796, 29722, 686 });
    }
    return {};
}

Tactic TankCooldown(PlayerbotAI* ai, bool major)
{
    Player* bot = ai->GetBot();
    // Stagger personal cooldowns and the healer's damage reductions.
    if (HasTankCooldown(bot))
        return {};

    if (major)
        return CastAvailable(ai, bot, { 871, 86659, 48792, 61336, 2565, 498, 55233, 22812 });

    return CastAvailable(ai, bot, { 2565, 498, 55233, 22812 });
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
        Aura const* aura = EncounterAura(boss, id);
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

bool ClearApproach(Position const& from, Position const& to, std::vector<Hazard> const& hazards)
{
    // Project each hazard centre onto the segment. A safe endpoint is
    // insufficient when a cave-in or a well covers the direct approach.
    float dx = to.GetPositionX() - from.GetPositionX();
    float dy = to.GetPositionY() - from.GetPositionY();
    float lengthSq = dx * dx + dy * dy;
    for (Hazard const& hazard : hazards)
    {
        float x = hazard.center.GetPositionX() - from.GetPositionX();
        float y = hazard.center.GetPositionY() - from.GetPositionY();
        float t = lengthSq > 0.0f ? std::clamp((x * dx + y * dy) / lengthSq, 0.0f, 1.0f) : 0.0f;
        if (hazard.center.IsInDist2d(from.GetPositionX() + t * dx, from.GetPositionY() + t * dy, hazard.radius))
            return false;
    }

    return true;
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

    // Prefer an exit that doesn't cross a second pool. Ignore effects
    // we're already inside and keep the nearest exit if we're surrounded.
    std::vector<Hazard> obstacles;
    for (Hazard const& hazard : hazards)
        if (bot->GetExactDist2d(hazard.center) >= hazard.radius)
            obstacles.push_back(hazard);

    Tactic fallback;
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

            bool const clear = ClearApproach(*bot, { x, y, z }, obstacles);
            if (!clear && fallback.response != Response::None)
                continue;

            float floor = bot->GetMapHeight(x, y, z + 3.0f, true, 10.0f);
            if (center && heightTolerance > 0.0f && std::abs(floor - center->GetPositionZ()) > heightTolerance)
                continue;

            if (std::isfinite(floor) && std::abs(floor - z) <= 4.0f && bot->IsWithinLOS(x, y, floor + 1.0f))
            {
                if (clear)
                    return Tactic::Dodge({ x, y, floor });

                fallback = Tactic::Dodge({ x, y, floor });
            }
        }

    return fallback;
}

Tactic JumpInPlace(Player* bot)
{
    if (bot->IsFalling())
        return {};

    for (uint8 i = 0; i < 4; ++i)
    {
        float angle = bot->GetOrientation() + i * float(M_PI) / 2.0f;
        float x = bot->GetPositionX() + std::cos(angle);
        float y = bot->GetPositionY() + std::sin(angle);
        float z = bot->GetPositionZ();
        float floor = bot->GetMapHeight(x, y, z + 1.0f, true, 3.0f);
        if (std::abs(floor - z) <= 0.5f && bot->IsWithinLOS(x, y, floor + 1.0f))
            return Tactic::Jump({ x, y, floor });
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
        case Response::PauseDamage:
            return bot->GetVictim() || AI_VALUE(Unit*, "current target") || bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL) ||
                (bot->GetPet() && bot->GetPet()->GetVictim());
        case Response::Stop:
        case Response::TurnAway:
        case Response::UseObject:
        case Response::Cast:
        case Response::SpellClick:
        case Response::Gossip:
        case Response::VehicleCast:
        case Response::Land:
            return true;
        case Response::RideWind:
            return botAI->CanMove() && !botAI->HasStrategy("stay", botAI->GetState());
        case Response::Jump:
        case Response::Move:
            if (!botAI->CanMove() || botAI->HasStrategy("stay", BOT_STATE_COMBAT))
            {
                _tactic = {};
                return false;
            }
            return !MovingToSafety(bot, context, _tactic);
        default:
            return false;
    }
}

bool EncounterAction::Execute(Event /*event*/)
{
    Tactic tactic = ChooseTactic(botAI);
    switch (tactic.response)
    {
        case Response::RideWind:
            if (GetDungeonHandler(bot) == HandleAlysrazor)
                return FlyWithAlysrazor(botAI, tactic.point);
            return RideWind(botAI, tactic.point);
        case Response::Focus:
            return Attack(botAI->GetUnit(tactic.target));
        case Response::PauseDamage:
            bot->InterruptSpell(CURRENT_AUTOREPEAT_SPELL);
            bot->AttackStop();
            bot->SetSelection(ObjectGuid::Empty);
            context->GetValue<Unit*>("current target")->Set(nullptr);
            if (bot->GetPet() && bot->GetPet()->GetVictim())
                botAI->PetFollow();
            return true;
        case Response::UseObject:
            if (GameObject* object = bot->GetGameObjectIfCanInteractWith(tactic.target))
                if (!object->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_IN_USE | GO_FLAG_NOT_SELECTABLE | GO_FLAG_LOCKED))
                {
                    if (tactic.gossipOption || tactic.spellId || GetDungeonHandler(bot) == HandleHalfus)
                    {
                        bot->GetMotionMaster()->Clear();
                        bot->StopMoving();
                        AI_VALUE(LastMovement&, "last movement").clear();
                        if (tactic.gossipOption)
                            return UseTimeTransit(bot, object, tactic.gossipOption);
                        if (tactic.spellId)
                            return bot->CastSpell(object, tactic.spellId) == SPELL_CAST_OK;
                        return OpenWhelpCage(bot, object);
                    }
                    object->Use(bot);
                    return true;
                }
            return false;
        case Response::Stop:
            bot->GetMotionMaster()->Clear();
            bot->StopMoving();
            AI_VALUE(LastMovement&, "last movement").clear();
            return true;
        case Response::TurnAway:
            if (tactic.target.IsEmpty())
            {
                // A sick player needs an empty cone, even when the boss
                // and the closest ally are on opposite sides.
                if (bot->IsNonMeleeSpellCast(false))
                    botAI->InterruptSpell();
                bot->StopMoving();
                bot->SetFacingTo(tactic.point.GetOrientation(), true);
                return true;
            }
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
            if (tactic.target.IsEmpty() && tactic.spellId)
                return bot->CastSpell(tactic.point, tactic.spellId) == SPELL_CAST_OK;
            if (Unit* caster = botAI->GetUnit(tactic.target))
            {
                DungeonHandler handler = GetDungeonHandler(bot);
                if ((handler == HandleNefarian || handler == HandleHalfus ||
                    handler == HandleValionaTheralion || handler == HandleAscendantCouncil || handler == HandleChogall ||
                    handler == HandleShannox || handler == HandleLordRhyolith || handler == HandleBethtilac ||
                    handler == HandleAlysrazor) &&
                    bot->IsHostileTo(caster) && !bot->HasInArc(float(M_PI), caster))
                {
                    // Turn for instant shots while preserving the kiting spline.
                    if (bot->isMoving())
                        bot->SetOrientation(bot->GetAngle(caster));
                    else
                        bot->SetFacingToObject(caster);
                }
                return botAI->CastSpell(tactic.spellId, caster);
            }
            return false;
        case Response::Jump:
        {
            if (GetDungeonHandler(bot) == HandleNefarian)
                return MoveOnBlackwingElevator(botAI, tactic);
            if (GetDungeonHandler(bot) == HandleBethtilac)
                return MoveOnCinderweb(botAI, tactic);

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
        case Response::Gossip:
        case Response::SpellClick:
        {
            bool gossip = tactic.response == Response::Gossip;
            Creature* npc = bot->GetNPCIfCanInteractWith(tactic.target, gossip ? UNIT_NPC_FLAG_GOSSIP : UNIT_NPC_FLAG_SPELLCLICK);
            // The friendly NPC interaction check rejects Magmaw. During
            // Massive Crash he explicitly permits a hostile spell-click.
            if (!npc && !gossip && bot->GetMapId() == 669 && bot->GetInstanceScript())
                if (Creature* boss = bot->GetInstanceScript()->GetCreature(0); boss && boss->GetGUID() == tactic.target &&
                    boss->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) &&
                    boss->HasFlag(UNIT_FIELD_FLAGS_2, UNIT_FLAG2_ALLOW_ENEMY_INTERACT) &&
                    bot->IsWithinDistInMap(boss, INTERACTION_DISTANCE) && bot->IsWithinLOSInMap(boss))
                    npc = boss;
            if (npc)
            {
                // Do not resume the old approach to the boarding point on arrival.
                bot->GetMotionMaster()->Clear();
                bot->StopMoving();
                AI_VALUE(LastMovement&, "last movement").clear();
                return gossip ? UseDungeonShortcut(bot, npc, tactic.gossipOption) : npc->HandleSpellClick(bot);
            }
            return false;
        }
        case Response::Move:
        {
            if (GetDungeonHandler(bot) == HandleNefarian)
                return MoveOnBlackwingElevator(botAI, tactic);
            if (GetDungeonHandler(bot) == HandleBethtilac && bot->GetPositionZ() >= 87.0f)
                return MoveOnCinderweb(botAI, tactic);

            if (MovingToSafety(bot, context, tactic) || !botAI->CanMove() || botAI->HasStrategy("stay", BOT_STATE_COMBAT))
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
