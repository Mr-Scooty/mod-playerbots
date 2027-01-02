/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "AllSpellScript.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "GameTime.h"
#include "GenericSpellActions.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "Pet.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "ThreatManager.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
enum ShannoxData : uint32
{
    Shannox        = 2,
    Riplimb        = 19,
    Rageface       = 20,
    Fetching       = 2,
    Spear          = 53752,
    CrystalTrap    = 53713,
    FireTrap       = 53724,
    Prison         = 53819,
    Imprisoned     = 99837,
    Wary           = 100167,
    Leap           = 99945,
    FaceRage       = 99947,
    Vulnerable     = 100129,
    JaggedTear     = 99937,
    Immolation     = 99838,
    ThrowCrystal   = 99836,
    ThrowFire      = 99839,
    Eruption       = 99841
};

Position Offset(Position const& from, float angle, float distance)
{
    return { from.GetPositionX() + std::cos(angle) * distance, from.GetPositionY() + std::sin(angle) * distance,
        from.GetPositionZ() };
}

EncounterTrigger* TriggerFor(PlayerbotAI* ai)
{
    return dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
}

bool SamePull(ShannoxPull const& pull, Creature* boss)
{
    return pull.boss == boss->GetGUID() && pull.instance == boss->GetInstanceId();
}

bool DryGround(Player* bot, Position const& pos)
{
    float x = pos.GetPositionX(), y = pos.GetPositionY();
    float ground = bot->GetMapHeight(x, y, pos.GetPositionZ() + 3.0f, true, 12.0f);
    return std::isfinite(ground) && std::abs(ground - pos.GetPositionZ()) < 6.0f &&
        !bot->GetMap()->IsInWater(bot->GetPhaseShift(), x, y, ground) && bot->IsWithinLOS(x, y, ground + 1.0f);
}

// A roaming pull has no fixed tank marks. Share the first bot's snapshot
// so that delayed combat updates and a moving puller don't rotate the raid.
void SetFormation(ShannoxPull& pull, Player* bot, Creature* boss)
{
    if (SamePull(pull, boss))
        return;

    pull = {};
    pull.boss = boss->GetGUID();
    pull.instance = boss->GetInstanceId();
    for (auto const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* other = bot->GetMap()->GetPlayer(member.guid); other && other != bot)
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(other))
                if (EncounterTrigger* trigger = TriggerFor(ai))
                {
                    auto const& first = trigger->GetShannoxPull();
                    if (SamePull(first, boss))
                    {
                        pull.center = first.center;
                        pull.axis = first.axis;
                        return;
                    }
                }

    Unit* puller = boss->GetVictim() ? boss->GetVictim() : bot;
    float approach = boss->GetAngle(puller);
    pull.center = Offset(*boss, approach, std::min(12.0f, boss->GetExactDist2d(puller) * 0.5f));
    pull.axis = approach + float(M_PI_2);
    for (float turn : { 0.0f, 0.52f, -0.52f, 1.05f, -1.05f, 1.57f })
        if (DryGround(bot, Offset(pull.center, pull.axis + turn, 26.0f)) &&
            DryGround(bot, Offset(pull.center, pull.axis + turn, -26.0f)))
        {
            pull.axis += turn;
            break;
        }
}

struct Raid
{
    std::vector<Player*> players;
    Player* main = nullptr;
    Player* off = nullptr;
    Player* pinned = nullptr;
    Creature* prison = nullptr;
    unsigned slot = 0;
    unsigned healers = 0;
    unsigned ranged = 0;
    bool atRange;

    Raid(Player* bot, Creature* boss)
    {
        atRange = IsHealer(bot) || (!IsTank(bot) && PlayerbotAI::IsRanged(bot, true));
        for (auto const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(member.guid);
            if (!player || !player->IsAlive() || player->IsBeingTeleported() || player->GetExactDist2d(boss) > 105.0f)
                continue;
            players.push_back(player);
            if (member.roles & lfg::PLAYER_ROLE_TANK)
            {
                if (!main || (member.flags & MEMBER_FLAG_MAINTANK))
                {
                    off = main;
                    main = player;
                }
                else if (!off)
                    off = player;
            }
            else if (player->GetSession()->IsBot())
            {
                if (bot == player)
                    slot = IsHealer(player) ? healers : ranged;
                if (IsHealer(player))
                    ++healers;
                else if (PlayerbotAI::IsRanged(player, true))
                    ++ranged;
            }

            if (EncounterAura(player, FaceRage))
                pinned = player;
            // Only free players. A hound's prison buys the tanks time
            // to lose Jagged Tear and releases itself after ten seconds.
            if (Aura* ice = EncounterAura(player, Imprisoned))
                if (Creature* crystal = ObjectAccessor::GetCreature(*player, ice->GetCasterGUID()))
                    if (crystal->GetEntry() == Prison && crystal->IsAlive() && (!prison || player == main || player == off))
                        prison = crystal;
        }
    }
};

Creature* Living(InstanceScript* instance, uint32 id)
{
    Creature* unit = instance->GetCreature(id);
    return unit && unit->IsAlive() ? unit : nullptr;
}

struct Field
{
    std::vector<Hazard> danger;
    std::vector<Creature*> crystals;
    Creature* spear = nullptr;
    bool fetching;
    bool mauling;

    Field(Player* bot, ShannoxPull& pull, Creature* boss, Creature* rip, Creature* rage)
    {
        fetching = rip && rip->IsAIEnabled() && rip->AI()->GetData(Fetching);
        mauling = rage && EncounterAura(rage, Vulnerable);
        auto now = GameTime::GetGameTimeSteadyPoint();
        std::erase_if(pull.impacts, [now](auto const& hit) { return hit.expires < now; });
        for (auto const& hit : pull.impacts)
            danger.push_back(hit.hazard);

        if (boss->IsAIEnabled())
            spear = ObjectAccessor::GetCreature(*boss, boss->AI()->GetGUID(Spear));
        if (spear && !fetching)
            danger.push_back({ *spear, 9.0f });

        for (uint32 entry : { CrystalTrap, FireTrap })
        {
            std::vector<Creature*> traps;
            bot->GetCreatureListWithEntryInGrid(traps, entry, 52.0f);
            for (Creature* trap : traps)
                if (trap->IsAlive() && std::abs(trap->GetPositionZ() - bot->GetPositionZ()) < 7.0f)
                {
                    // The two-yard trigger also includes both combat reaches.
                    danger.push_back({ *trap, 2.8f + bot->GetCombatReach() + trap->GetCombatReach() });
                    if (entry == CrystalTrap)
                        crystals.push_back(trap);
                }
        }
    }

    Tactic KiteSpear(Player* bot, Creature* boss, Creature* rip, ShannoxPull const& pull) const
    {
        if (!spear || fetching || rip->HasAura(Imprisoned) || rip->GetVictim() != bot)
            return {};

        // Pull Riplimb sideways during the four seconds before he goes
        // passive. A straight retreat would put him too far from Shannox.
        float side = pull.axis + float(M_PI_2);
        if (std::cos(spear->GetAngle(bot) - side) < 0.0f)
            side += float(M_PI);
        Position origin = Offset(pull.center, pull.axis, -24.0f);
        std::vector<Hazard> obstacles;
        for (auto const& hazard : danger)
            if (bot->GetExactDist2d(hazard.center) >= hazard.radius)
                obstacles.push_back(hazard);
        for (float direction : { side, side + float(M_PI) })
        {
            Position spot = Offset(origin, direction, 24.0f);
            if (spot.GetExactDist2d(boss) > 56.0f)
                spot = Offset(*boss, boss->GetAngle(spot), 56.0f);
            if (spot.GetExactDist2d(spear) < 12.0f)
                continue;
            if (bot->GetExactDist2d(spot) < 2.0f)
                return Tactic::Hold();
            if (std::ranges::any_of(danger, [&](Hazard const& hazard)
                { return spot.GetExactDist2d(hazard.center) < hazard.radius; }))
                continue;
            if (ClearApproach(*bot, spot, obstacles) && DryGround(bot, spot))
                return TakeCover(bot, spot);
        }
        return {};
    }

    // Keep repositions short enough to react to new traps. If a trap
    // cuts off the direct path, take a step around its nearest edge.
    Tactic Approach(Player* bot, Position const& dest, float tolerance = 2.0f) const
    {
        float distance = bot->GetExactDist2d(dest);
        if (distance <= tolerance)
            return {};
        float angle = bot->GetAngle(dest);
        for (float turn : { 0.0f, 0.5f, -0.5f, 1.0f, -1.0f, 1.48f, -1.48f })
        {
            float step = std::min(distance, turn == 0.0f ? 14.0f : 6.0f);
            Position point = Offset(*bot, angle + turn, step);
            if (turn && point.GetExactDist2d(dest) >= distance + 1.5f)
                continue;
            if (ClearApproach(*bot, point, danger) && DryGround(bot, point))
                return PositionAt(bot, point, 0.75f);
        }
        return {};
    }
};

Tactic Pause()
{
    return { Response::PauseDamage, {}, {}, 0, true };
}

unsigned Tears(Player* player)
{
    if (Aura* tear = EncounterAura(player, JaggedTear))
        return tear->GetStackAmount();
    return 0;
}

bool HoldDamage(Creature* target, Creature* boss, Creature* rip, Creature* rage)
{
    if (target == boss)
        return (rip || rage) && boss->GetHealthPct() <= 33.0f;
    return target == rip && rip && rip->GetHealthPct() <= 8.0f && (rage || boss->GetHealthPct() > 35.0f);
}

Tactic Snare(PlayerbotAI* ai, Creature* rip)
{
    // Dogged Determination limits slowing, but a snare early in the
    // retrieval still extends the window without either tank being hit.
    if (!rip || rip->HasAura(Imprisoned) || rip->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED))
        return {};
    switch (ai->GetBot()->getClass())
    {
        case CLASS_HUNTER:       return CastAvailable(ai, rip, { 5116 });
        case CLASS_DEATH_KNIGHT: return CastAvailable(ai, rip, { 45524 });
        case CLASS_MAGE:         return CastAvailable(ai, rip, { 31589, 116 });
        case CLASS_SHAMAN:       return CastAvailable(ai, rip, { 8056 });
        case CLASS_WARRIOR:      return CastAvailable(ai, rip, { 1715 });
        default:                 return {};
    }
}

Tactic TrapHound(Player* bot, Creature* boss, Creature* dog, Field const& field)
{
    if (dog->HasAura(Imprisoned) || EncounterAura(dog, Wary))
        return {};

    for (Creature* trap : field.crystals)
    {
        // Line the hound up with the trap without sending the tank through it.
        float distance = dog->GetExactDist2d(trap);
        if (distance > 16.0f || distance < 2.0f)
            continue;
        Position beyond = Offset(*trap, dog->GetAngle(trap), 9.0f);
        if (boss->GetExactDist2d(beyond) < 55.0f && bot->GetExactDist2d(beyond) < 24.0f &&
            ClearApproach(*bot, beyond, field.danger) && DryGround(bot, beyond))
            return PositionAt(bot, beyond, 1.0f);
    }
    return {};
}

// Plan the return line before the throw. A crystal between the hound and
// the boss is useful even if the off-tank cannot lead the dog across it.
Position LineUpCrystal(Position const& mark, Creature* boss, Creature* rip, Field const& field)
{
    Position best = mark;
    float deviation = 22.0f;
    float separation = boss->GetExactDist2d(mark);
    if (field.fetching || field.spear || rip->HasAura(Imprisoned) || EncounterAura(rip, Wary))
        return best;
    for (Creature* crystal : field.crystals)
    {
        float distance = boss->GetExactDist2d(crystal);
        if (distance < 18.0f || distance > separation - 10.0f)
            continue;
        Position candidate = Offset(*boss, boss->GetAngle(crystal), separation);
        float delta = candidate.GetExactDist2d(mark);
        if (delta < deviation)
        {
            best = candidate;
            deviation = delta;
        }
    }
    return best;
}

Tactic Tank(PlayerbotAI* ai, Raid const& raid, ShannoxPull const& pull, Field const& field,
    Creature* boss, Creature* rip, Creature* rage)
{
    Player* bot = ai->GetBot();
    bool primary = bot == raid.main;
    Creature* target = primary ? boss : rip;
    bool waiting = !primary && (field.fetching || target->HasAura(Imprisoned));
    bool burn = !rip && !rage;
    bool hold = HoldDamage(target, boss, rip, rage) || target->HasAura(Imprisoned);

    if (hold && bot->GetVictim())
        return Pause();
    if (bot->HealthBelowPct(50) || burn || Tears(bot) >= 3)
        if (Tactic cd = TankCooldown(ai, burn || bot->HealthBelowPct(40)); cd.response == Response::Cast)
            return cd;

    if (!hold && bot->GetVictim() != target)
        return Tactic::Focus(target);

    // Both targets are taunt immune. Earn the first hit before running
    // to the tank mark, and recover a loose target by building real threat.
    if (!waiting && !hold && (target->GetVictim() != bot || target->GetThreatManager().GetThreat(bot) <= 0.0f))
    {
        if (Tactic tag = CastAvailable(ai, target, { 23922, 35395, 33878, 49998, 20271, 57755, 16857, 45477, 47541, 20243 });
            tag.response == Response::Cast)
            return tag;
        if ((!rip || boss->GetExactDist2d(rip) > 20.0f) && (!rage || target->GetExactDist2d(rage) > 20.0f))
            if (Tactic shield = CastAvailable(ai, target, { 31935 }); shield.response == Response::Cast)
                return shield;
        if (Tactic tag = CastAvailable(ai, target, { 78, 33745 }); tag.response == Response::Cast)
            return tag;
        if (!bot->IsWithinMeleeRange(target))
            if (Tactic move = field.Approach(bot, *target); move.response == Response::Move)
                return move;
        return Tactic::Focus(target);
    }

    float direction = pull.axis + (primary ? 0.0f : float(M_PI));
    Player* partner = primary ? raid.off : raid.main;
    if (partner && !partner->GetSession()->IsBot() && partner->GetExactDist2d(pull.center) > 10.0f)
        direction = partner->GetAngle(pull.center);
    float distance = 29.0f;
    if (!primary && !waiting)
    {
        // Lead Riplimb onto a fresh crystal while he still follows us.
        // Once the spear lands he will ignore the tank until delivery.
        if (!field.spear && Tears(bot) >= 2)
            if (Tactic line = TrapHound(bot, boss, rip, field); line.response != Response::None)
                return line;
        if (field.spear)
            return hold ? Pause() : Tactic::Focus(target);
    }
    if (primary && field.fetching && Tears(bot))
        distance = 35.0f;

    Position mark = Offset(pull.center, direction, distance);
    if (primary && field.fetching && Tears(bot) && rip->GetExactDist2d(boss) < 44.0f)
    {
        // Make the carrier turn on the last leg, keeping the boss on
        // our side of the ranged group and the tank in healing range.
        float side = direction + float(M_PI_2);
        if (std::cos(pull.center.GetAngle(bot) - side) < 0.0f)
            side += float(M_PI);
        mark = Offset(mark, side, 16.0f);
    }
    // Follow a human co-tank's placement, but leave a margin inside
    // Separation Anxiety even when moving away from the spear.
    Creature* other = primary ? rip : boss;
    if (other && other->GetExactDist2d(mark) > 55.0f)
        mark = Offset(*other, other->GetAngle(mark), 55.0f);
    if (!primary)
        mark = LineUpCrystal(mark, boss, rip, field);
    if (primary && rage && rage->GetExactDist2d(mark) > 55.0f)
        mark = Offset(*rage, rage->GetAngle(mark), 55.0f);
    if (Tactic move = field.Approach(bot, mark, 3.0f); move.response == Response::Move)
        return move;

    if (hold)
        return Pause();
    if (!primary && field.fetching)
        if (Tactic slow = Snare(ai, rip); slow.response == Response::Cast)
            return slow;
    return Tactic::Focus(target);
}

Tactic Heal(PlayerbotAI* ai, Raid const& raid, bool burn)
{
    Player* bot = ai->GetBot();
    Player* patient = nullptr;
    float best = 0.0f;
    for (Player* player : raid.players)
    {
        if (!bot->IsWithinDistInMap(player, 40.0f) || player->HasAura(Imprisoned) || !bot->IsWithinLOSInMap(player))
            continue;
        bool pinned = raid.pinned == player;
        if (!pinned && player->HealthAbovePct(90))
            continue;
        float urgency = 100.0f - player->GetHealthPct();
        if (pinned)
            urgency += 65.0f;
        if (player == raid.main || player == raid.off)
            urgency += 8.0f + 3.0f * Tears(player) + (burn && player == raid.main ? 15.0f : 0.0f);
        if (EncounterAura(player, Immolation))
            urgency += 10.0f;
        if (urgency > best)
        {
            patient = player;
            best = urgency;
        }
    }
    if (patient)
    {
        if (patient == raid.pinned)
            if (Tactic fast = CastAvailable(ai, patient, { 33206, 47788, 17, 20473, 47540, 61295, 8936, 2061, 8004, 19750 });
                fast.response == Response::Cast)
                return fast;
        return HealFocusedTarget(ai, patient, burn || Tears(patient) >= 3 || best > 55.0f);
    }
    return {};
}

Creature* DamageTarget(Raid const& raid, Field const& field, Creature* boss, Creature* rip, Creature* rage)
{
    if (field.mauling && !rage->HasAura(Imprisoned))
        return rage;
    if (raid.prison)
        return raid.prison;
    if (rage && !rage->HasAura(Imprisoned))
        return rage;

    // Burn Rageface first. Match Riplimb's remaining health to the
    // portion of Shannox above 35%, leaving room for dots and missiles.
    if (rip && !rip->HasAura(Imprisoned) && !HoldDamage(rip, boss, rip, rage))
    {
        float remaining = boss->GetHealthPct() - 35.0f;
        float lead = rip->GetHealthPct() - (10.0f + remaining * 90.0f / 65.0f);
        if (remaining <= 0.0f || (!rage && (lead > 16.0f || (raid.atRange && lead > -12.0f))))
            return rip;
    }
    if (HoldDamage(boss, boss, rip, rage))
        return nullptr;
    return boss;
}

Tactic BreakFaceRage(PlayerbotAI* ai, Creature* rage)
{
    // A single hit must clear 30k (10) or 45k (25). Prefer large
    // direct hits during the guaranteed-crit window over dots/channels.
    switch (ai->GetBot()->getClass())
    {
        case CLASS_MAGE:
            if (ai->GetBot()->HasAura(48108)) // Hot Streak
                if (Tactic pyro = CastAvailable(ai, rage, { 92315 }); pyro.response == Response::Cast)
                    return pyro;
            return CastAvailable(ai, rage, { 30451, 133, 116 });
        case CLASS_HUNTER:       return CastAvailable(ai, rage, { 19434, 53209, 3044 });
        case CLASS_WARLOCK:      return CastAvailable(ai, rage, { 50796, 29722, 686 });
        case CLASS_PRIEST:       return CastAvailable(ai, rage, { 8092, 32379 });
        case CLASS_SHAMAN:       return CastAvailable(ai, rage, { 51505, 403, 60103 });
        case CLASS_DRUID:        return CastAvailable(ai, rage, { 78674, 2912, 5221, 5176 });
        case CLASS_DEATH_KNIGHT: return CastAvailable(ai, rage, { 49020, 49143, 55090 });
        case CLASS_PALADIN:      return CastAvailable(ai, rage, { 85256, 35395 });
        case CLASS_WARRIOR:      return CastAvailable(ai, rage, { 12294, 23881, 1464 });
        case CLASS_ROGUE:        return CastAvailable(ai, rage, { 1329, 1752 });
        default:                 return {};
    }
}

Tactic Formation(Player* bot, Raid const& raid, Field const& field, ShannoxPull const& pull,
    Creature* boss, Creature* target)
{
    if (raid.atRange)
    {
        bool healer = IsHealer(bot);
        float count = std::max(1u, healer ? raid.healers : raid.ranged);
        float angle = pull.axis + float(M_PI_2) * (healer ? 1.0f : -1.0f);
        float spread = ((raid.slot + 0.5f) / count - 0.5f) * 1.3f;
        Position spot = Offset(pull.center, angle + spread, healer ? 8.0f : (raid.slot % 2 ? 16.0f : 10.0f));
        // Keep the ranged line in reach of the main tank's Hand of
        // Protection while Rageface is alive, even during a spear kite.
        if (target && target->GetEntry() == 53695 && raid.main && raid.main->getClass() == CLASS_PALADIN &&
            raid.main->GetExactDist2d(spot) > 29.0f)
            spot = Offset(*raid.main, raid.main->GetAngle(spot), 27.0f);
        if (target && target->GetExactDist2d(spot) > 28.0f)
            spot = Offset(*target, target->GetAngle(spot), 26.0f);
        if (healer && raid.main && raid.main->GetExactDist2d(spot) > 37.0f)
            spot = Offset(*raid.main, raid.main->GetAngle(spot), 34.0f);
        return field.Approach(bot, spot, 4.0f);
    }

    Unit* victim = target->GetVictim();
    float back = victim ? target->GetAngle(victim) + float(M_PI) : target->GetAngle(pull.center);
    if (target == boss && !victim)
        back = pull.axis + float(M_PI);
    float reach = bot->GetMeleeRange(target) - 1.6f;
    if (bot->IsWithinMeleeRange(target) && (target != boss || std::cos(back - boss->GetAngle(bot)) > 0.0f))
        return {};
    return field.Approach(bot, Offset(*target, back, reach), 1.25f);
}
}

bool BlockShannoxAction(Player* bot, Action* action, Tactic const& tactic)
{
    auto* cast = dynamic_cast<CastSpellAction*>(action);
    if (!cast)
        return false;
    std::string const spell = cast->getSpell();
    if (IsTank(bot) && (spell == "battle stance" || spell == "berserker stance" || spell == "cat form" ||
        spell == "unholy presence" || spell == "frost presence"))
        return true;
    InstanceScript* instance = bot->GetInstanceScript();
    bool hounds = Living(instance, Riplimb) || Living(instance, Rageface);
    if (hounds && (spell == "rapid fire" || spell == "arcane power" || spell == "icy veins" || spell == "adrenaline rush"))
        return true;
    if (hounds && (spell == "multi-shot" || spell == "blade flurry" || spell == "cleave" || spell == "divine storm" ||
        spell == "chain lightning" || spell == "thunder clap" || spell == "avenger's shield" ||
        spell == "swipe" || spell == "howling blast" || spell == "whirlwind" || spell == "consecration" ||
        spell == "death and decay" || spell == "heart strike" || spell == "hammer of the righteous"))
        return true;

    if (Unit* target = cast->GetTarget(); target && bot->IsHostileTo(target))
    {
        if (target->HasAura(Imprisoned))
            return true;
        if (tactic.response == Response::Focus && target->GetGUID() != tactic.target)
            return true;
        if (target->GetEntry() == Prison)
            return tactic.target != target->GetGUID();
    }
    return false;
}

Tactic HandleShannox(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!instance || bot->GetMapId() != 720 || bot->GetMap()->IsHeroic() || instance->GetBossState(Shannox) != IN_PROGRESS ||
        !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) || ai->HasStrategy("stay", ai->GetState()))
        return {};

    Creature* boss = Living(instance, Shannox);
    EncounterTrigger* trigger = TriggerFor(ai);
    if (!boss || !trigger || bot->GetExactDist2d(boss) > 105.0f)
        return {};
    if (bot->HasAura(Imprisoned) || EncounterAura(bot, FaceRage))
        return Tactic::Hold();

    auto& pull = trigger->GetShannoxPull();
    SetFormation(pull, bot, boss);
    Creature* rip = Living(instance, Riplimb);
    Creature* rage = Living(instance, Rageface);
    Field field(bot, pull, boss, rip, rage);
    Raid raid(bot, boss);
    if (bot == raid.off && rip && field.spear && !field.fetching && rip->GetVictim() == bot)
    {
        if (Tactic line = TrapHound(bot, boss, rip, field); line.response == Response::Move)
            return Tactic::Dodge(line.point);
        if (Tactic kite = field.KiteSpear(bot, boss, rip, pull); kite.response == Response::Move)
            return kite;
    }
    if (Tactic escape = Avoid(bot, field.danger, boss, 70.0f, 9.0f); escape.response == Response::Move)
        return escape;

    // Stop residual damage before switching targets. PauseDamage also
    // calls the pet back and cancels Auto Shot through EncounterAction.
    auto protectedTarget = [&](Unit* unit)
    {
        return unit && ((unit == boss && HoldDamage(boss, boss, rip, rage)) ||
            (unit == rip && HoldDamage(rip, boss, rip, rage)) ||
            ((unit == rip || unit == rage) && unit->HasAura(Imprisoned)));
    };
    if (protectedTarget(bot->GetVictim()) || (bot->GetPet() && protectedTarget(bot->GetPet()->GetVictim())))
        return Pause();
    for (CurrentSpellTypes slot : { CURRENT_GENERIC_SPELL, CURRENT_CHANNELED_SPELL, CURRENT_AUTOREPEAT_SPELL })
        if (Spell* spell = bot->GetCurrentSpell(slot))
            if (Unit* aimed = spell->m_targets.GetUnitTarget(); protectedTarget(aimed) ||
                (field.mauling && aimed && aimed->IsCreature() && aimed != rage && !IsTank(bot) && !IsHealer(bot)))
                return Pause();

    // Allow time for a direct hit. Cover a continuing maul with
    // physical immunity before the ramp becomes lethal. Never take a
    // tank off the threat table or spend a second paladin's cooldown.
    if (bot->getClass() == CLASS_PALADIN && raid.pinned && raid.pinned != raid.main && raid.pinned != raid.off &&
        !raid.pinned->HasAura(25771) && !raid.pinned->HasAura(1022))
        if (Aura* maul = EncounterAura(raid.pinned, FaceRage);
            maul && (maul->GetMaxDuration() - maul->GetDuration() >= 1500 || raid.pinned->HealthBelowPct(50)))
            if (Tactic protect = CastAvailable(ai, raid.pinned, { 1022 }); protect.response == Response::Cast)
                return protect;

    bool burn = !rip && !rage;
    if (burn)
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;
    if (bot == raid.main || (rip && bot == raid.off))
        return Tank(ai, raid, pull, field, boss, rip, rage);

    // Keep clear of Arcing Slash even when a dog or prison draws
    // melee across Shannox. His victim tells us where he will face.
    if (Unit* victim = boss->GetVictim(); victim && victim != bot && bot->GetExactDist2d(boss) < 11.0f &&
        std::cos(boss->GetAngle(victim) - boss->GetAngle(bot)) > 0.4f)
    {
        Position behind = Offset(*boss, boss->GetAngle(victim), -6.0f);
        if (Tactic move = field.Approach(bot, behind); move.response == Response::Move)
            return Tactic::Dodge(move.point);
    }

    if (IsHealer(bot))
    {
        if (Tactic heal = Heal(ai, raid, burn); heal.response == Response::Cast)
            return heal;
        if (Tactic move = Formation(bot, raid, field, pull, boss, nullptr); move.response == Response::Move)
            return move;
        return Tactic::Hold();
    }

    Creature* target = DamageTarget(raid, field, boss, rip, rage);
    if (!target)
        return Pause();
    Player* tank = target == boss ? raid.main : target == rip ? raid.off : nullptr;
    if (tank && tank != bot)
    {
        auto const& threat = target->GetThreatManager();
        if (threat.GetThreat(bot) >= 0.85f * threat.GetThreat(tank))
            return Pause();
    }
    // Start winding up during the leap so the hit lands after the pin.
    if (target == rage && (field.mauling || rage->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE))
        if (Tactic hit = BreakFaceRage(ai, rage); hit.response == Response::Cast)
            return hit;
    if (bot->GetVictim() != target)
        return Tactic::Focus(target);

    if (field.fetching && !field.mauling && !raid.prison && !HoldDamage(rip, boss, rip, rage) &&
        !(rage && bot->GetMap()->Is25ManRaid() && bot->getClass() == CLASS_MAGE) &&
        (!raid.off || rip->GetThreatManager().GetThreat(bot) < 0.7f * rip->GetThreatManager().GetThreat(raid.off)))
        if (Tactic slow = Snare(ai, rip); slow.response == Response::Cast)
            return slow;

    if (Tactic move = Formation(bot, raid, field, pull, boss, target); move.response == Response::Move)
        return move;
    // Keep the attack power and focus for an Aimed Shot in reserve.
    if (target == rage && bot->getClass() == CLASS_HUNTER && !field.mauling)
    {
        if (!bot->HasAura(13165))
            if (Tactic hawk = CastAvailable(ai, bot, { 13165 }); hawk.response == Response::Cast)
                return hawk;
        if (bot->GetPower(POWER_FOCUS) < 60)
            if (Tactic steady = CastAvailable(ai, target, { 56641, 77767 }); steady.response == Response::Cast)
                return steady;
    }

    // Stack Arcane Blast on Rageface before the 45k break check. At
    // low mana, leave recovery and the normal rotation to the class AI.
    if (target == rage && bot->GetMap()->Is25ManRaid() && bot->getClass() == CLASS_MAGE &&
        bot->GetPower(POWER_MANA) > bot->GetMaxPower(POWER_MANA) / 2)
        if (Tactic build = CastAvailable(ai, target, { 30451 }); build.response == Response::Cast)
            return build;
    if (burn)
        if (Tactic burst = BurstDamage(ai, boss); burst.response == Response::Cast)
            return burst;
    return Tactic::Focus(target);
}

// Start moving on the throw, before the trap has armed. Each line of
// Magma Rupture has its own missile destination and travel time.
class ShannoxBotSpells : public AllSpellScript
{
public:
    ShannoxBotSpells() : AllSpellScript("playerbots_shannox") { }

    void OnSpellCast(Spell* spell, WorldObject* caster, SpellInfo const* info, bool /*skipCheck*/) override
    {
        bool maul = (info->Id == Leap || info->Id == FaceRage) && caster->GetEntry() == 53695;
        if (!maul && ((info->Id != Eruption && info->Id != ThrowCrystal && info->Id != ThrowFire) ||
            caster->GetEntry() != 53691 || !spell->m_targets.HasDst()))
            return;
        if (caster->GetMapId() != 720 || caster->GetMap()->IsHeroic())
            return;
        InstanceScript* instance = caster->GetInstanceScript();
        if (!instance || instance->GetBossState(Shannox) != IN_PROGRESS)
            return;
        Creature* boss = instance->GetCreature(Shannox);
        if (!boss)
            return;

        auto now = GameTime::GetGameTimeSteadyPoint();
        for (auto const& ref : caster->GetMap()->GetPlayers())
        {
            Player* player = ref.GetSource();
            if (!player || !player->IsAlive() || !player->GetGroup() || !player->GetSession()->IsBot())
                continue;
            PlayerbotAI* ai = GET_PLAYERBOT_AI(player);
            if (!ai || !ai->HasStrategy("cataclysm dungeons", BOT_STATE_COMBAT) || ai->HasStrategy("stay", ai->GetState()))
                continue;
            if (maul)
            {
                ai->SetNextCheckDelay(0);
                continue;
            }
            Position const& dest = *spell->m_targets.GetDstPos();
            if (player->GetExactDist2d(dest) > 40.0f)
                continue;
            if (EncounterTrigger* trigger = TriggerFor(ai))
            {
                auto& pull = trigger->GetShannoxPull();
                SetFormation(pull, player, boss);
                float radius = info->Id == Eruption ? 3.5f : 6.0f;
                std::erase_if(pull.impacts, [now](auto const& hit) { return hit.expires < now; });
                pull.impacts.push_back({ { dest, radius }, now + Milliseconds(spell->GetDelayMoment() + 250) });
                if (player->GetExactDist2d(dest) < radius)
                    ai->SetNextCheckDelay(0);
            }
        }
    }
};
}

void AddShannoxBotScripts()
{
    new CataclysmDungeons::ShannoxBotSpells();
}
