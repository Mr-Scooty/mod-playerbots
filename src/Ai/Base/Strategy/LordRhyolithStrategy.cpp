/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "DynamicObject.h"
#include "GameTime.h"
#include "GenericSpellActions.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>


namespace CataclysmDungeons
{
namespace
{
enum RhyolithData : uint32
{
    Rhyolith        = 1,
    LeftFoot        = 8,
    RightFoot       = 9,
    Exposed         = 53772,
    Volcano         = 52582,
    HeatedVolcano   = 54071,
    Crater          = 52866,
    Fragment        = 52620,
    Spark           = 53211,
    Meltdown        = 98646,
    InfernalRage    = 98596,
    Magma           = 98472,
    MagmaFlow       = 97230,
    Superheated     = 101304,
    Stomp           = 97282,
    BurningFeet     = 98837
};

Position const Center = { -371.5774f, -318.6807f, 100.3f };
constexpr float SafeRadius = 44.0f;

Position Offset(Position const& from, float angle, float distance)
{
    return { from.GetPositionX() + distance * std::cos(angle), from.GetPositionY() + distance * std::sin(angle),
        Center.GetPositionZ() };
}

struct Raid
{
    std::vector<Player*> players;
    Player* main = nullptr;
    Player* off = nullptr;
    Player* caller = nullptr;
    unsigned slot = 0;
    unsigned ranged = 0;
    bool atRange;
    bool healthy = true;

    explicit Raid(Player* bot) : atRange(!IsTank(bot) && PlayerbotAI::IsRanged(bot, true))
    {
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(member.guid);
            if (!player || !player->IsAlive() || player->IsBeingTeleported() || player->GetExactDist2d(Center) > 65.0f)
                continue;

            players.push_back(player);
            if (player->HealthBelowPct(90))
                healthy = false;
            if (IsTank(player))
            {
                if (!main || (member.flags & MEMBER_FLAG_MAINTANK))
                {
                    off = main;
                    main = player;
                }
                else if (!off)
                    off = player;
            }
            else if (!IsHealer(player) && player->GetSession()->IsBot())
            {
                if (!caller)
                    caller = player;
                if (!PlayerbotAI::IsRanged(player, true))
                    continue;
                if (player == bot)
                    slot = ranged;
                ++ranged;
            }
        }
    }
};

struct Platform
{
    std::vector<Hazard> danger;
    std::vector<Creature*> heated;
    std::vector<Creature*> dormant;
    unsigned fragments = 0;
    Creature* spark = nullptr;
    Creature* looseSpark = nullptr;
    Creature* loose = nullptr;
    Creature* urgent = nullptr;
    unsigned nearby = 0;
    unsigned rage = 0;
    int32 meltdown = 30000;

    Platform(Player* bot, Raid const& raid)
    {
        std::vector<Creature*> units;
        bot->GetCreatureListWithEntryInGrid(units, 0, 115.0f);
        for (Creature* unit : units)
        {
            if (!unit->IsAlive())
                continue;

            switch (unit->GetEntry())
            {
                case HeatedVolcano:
                    heated.push_back(unit);
                    break;
                case Volcano:
                    dormant.push_back(unit);
                    break;
                case Crater:
                {
                    if (unit->GetDynObject(Magma))
                        danger.push_back({ *unit, 6.5f });
                    // Each arm winds independently. Use the actual missile positions
                    // until the crater detonates and removes the ground effects.
                    auto lines = unit->GetDynObjects(MagmaFlow);
                    float tip = 0.0f;
                    for (DynamicObject* line : lines)
                        tip = std::max(tip, line->GetExactDist2d(unit));
                    for (DynamicObject* line : lines)
                    {
                        if (bot->GetExactDist2d(line) > 36.0f)
                            continue;
                        danger.push_back({ *line, 3.5f });

                        // The front advances five yards a second. Clear
                        // the next pulse before it reaches the bot.
                        if (tip > 4.0f && tip < 39.0f && line->GetExactDist2d(unit) > tip - 0.5f)
                            danger.push_back({ Offset(*unit, unit->GetAngle(line), std::min(40.0f, tip + 4.0f)), 4.5f });
                    }
                    break;
                }
                case Fragment:
                {
                    ++fragments;
                    if (bot->GetExactDist2d(unit) < 8.0f)
                        ++nearby;
                    if (unit->GetVictim() != raid.main && (!loose || bot->GetExactDist2d(unit) < bot->GetExactDist2d(loose)))
                        loose = unit;

                    Aura* fuse = EncounterAura(unit, Meltdown);
                    int32 left = fuse ? fuse->GetDuration() : 30000;
                    if (!urgent || left < meltdown || (left == meltdown && unit->GetHealth() < urgent->GetHealth()))
                    {
                        urgent = unit;
                        meltdown = left;
                    }
                    break;
                }
                case Spark:
                {
                    Aura* stacks = EncounterAura(unit, InfernalRage);
                    unsigned count = stacks ? stacks->GetStackAmount() : 0;
                    if (!spark || count > rage)
                    {
                        spark = unit;
                        rage = count;
                    }
                    Player* tank = raid.off ? raid.off : raid.main;
                    if (unit->GetVictim() != tank)
                        looseSpark = unit;
                    if (bot != tank)
                        danger.push_back({ *unit, 15.0f });
                    break;
                }
            }
        }
    }

    Tactic Approach(Player* bot, Position const& dest, float tolerance) const
    {
        if (bot->GetExactDist2d(dest) <= tolerance)
            return {};

        // A moving foot can be over a crater. Approach the nearest safe
        // side instead of alternating between running in and dodging out.
        auto clear = [&](Position const& pos)
        {
            return pos.GetExactDist2d(Center) <= SafeRadius && ClearApproach(*bot, pos, danger);
        };
        if (clear(dest))
            return PositionAt(bot, dest, tolerance);

        float best = bot->GetExactDist2d(dest) + 1.0f;
        Tactic move;
        float heading = bot->GetAngle(dest);
        for (float distance : { 6.0f, 12.0f, 20.0f })
            for (int i = -4; i <= 4; ++i)
            {
                Position point = Offset(*bot, heading + i * float(M_PI) / 8.0f, distance);
                float score = point.GetExactDist2d(dest) + 0.25f * std::abs(i);
                if (score >= best || !clear(point))
                    continue;

                Tactic candidate = PositionAt(bot, point);
                if (candidate.response == Response::Move)
                {
                    move = candidate;
                    best = score;
                }
            }
        return move;
    }
};

float Bearing(float angle)
{
    return std::remainder(angle, float(2 * M_PI));
}

void CallTurn(PlayerbotAI* ai, Creature* foot)
{
    Player* master = ai->GetMaster();
    if (!master || !ai->HasRealPlayerMaster() || !master->IsAlive() || !master->IsInMap(ai->GetBot()) ||
        master->GetGroup() != ai->GetBot()->GetGroup() || IsTank(master) || IsHealer(master))
        return;

    auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
    if (!trigger)
        return;

    auto& call = trigger->GetRhyolithCall();
    auto now = GameTime::GetGameTimeSteadyPoint();
    if (call.foot == foot->GetGUID() || call.next > now)
        return;

    call.foot = foot->GetGUID();
    call.next = now + std::chrono::seconds(6);
    ai->TellMasterNoFacing(foot->GetEntry() == 52577 ? "Turn left! Attack the Left Foot." : "Turn right! Attack the Right Foot.");
}

Creature* Steer(Creature* boss, Creature* left, Creature* right, Platform const& field, PlayerbotAI* ai, Raid const& raid)
{
    // The controller samples the balance once per second. Damage remains
    // in the previous sample too, so ease off before reaching the heading.
    int32 balance = int32(boss->AI()->GetData(0)) - 25;
    float heading = boss->GetOrientation() - balance * float(M_PI_4) * 0.015f;
    float inward = Bearing(boss->GetAngle(Center) - heading);
    float radius = boss->GetExactDist2d(Center);
    float side = inward >= 0.0f ? 1.0f : -1.0f;

    // Circle well inside the lip between activations. Start the return
    // turn early, especially when Burning Feet doubles walking speed.
    float ahead = Offset(*boss, heading, boss->HasAura(BurningFeet) ? 36.0f : 25.0f).GetExactDist2d(Center);
    float turn = inward - side * std::clamp(1.26f - 0.066f * (radius - 14.0f), 0.25f, 2.0f);
    float best = 1000.0f;
    for (Creature* volcano : field.heated)
    {
        // A volcano beyond the lava edge cannot be approached safely.
        if (volcano->GetExactDist2d(Center) > 50.0f)
            continue;
        float angle = Bearing(boss->GetAngle(volcano) - heading);
        float distance = boss->GetExactDist2d(volcano);
        float score = distance + 18.0f * std::abs(angle);
        if (score >= best)
            continue;

        // Contact is within ten yards. Aim for the inside half of
        // perimeter volcanoes to leave room for the next turn.
        Position aim = Offset(*volcano, volcano->GetAngle(Center),
            std::clamp(volcano->GetExactDist2d(Center) - 25.0f, 0.0f, 6.0f));
        turn = Bearing(boss->GetAngle(aim) - heading);
        best = score;
    }

    if (ahead > 32.0f && std::abs(inward) > 1.2f)
        turn = inward;
    else if (field.heated.empty())
    {
        // Leave unlit volcanoes available for the next activation.
        for (Creature* volcano : field.dormant)
        {
            float angle = Bearing(boss->GetAngle(volcano) - heading);
            if (std::abs(angle) < 0.55f && boss->GetExactDist2d(volcano) < 22.0f)
                turn = std::copysign(std::max(std::abs(turn), 0.65f), turn);
        }
    }

    // When cutting through the middle, keep rotating in the same
    // direction. The bearing to the centre flips as we pass it.
    if (field.heated.empty() && radius < 17.0f && std::abs(std::sin(inward) * radius) < 8.0f && std::abs(balance) > 5)
        turn = balance > 0 ? -1.0f : 1.0f;

    Player* bot = ai->GetBot();
    if (std::abs(turn) > 0.15f)
    {
        Creature* foot = turn > 0 ? left : right;
        if (bot == raid.caller && std::abs(turn) > 0.65f)
            CallTurn(ai, foot);
        return foot;
    }

    // Correct a heavy foot (including damage from human players and
    // pets). Otherwise split the raid and keep doing shared damage.
    if (std::abs(balance) > 8)
        return balance > 0 ? left : right;
    return bot->GetGUID().GetCounter() % 2 ? left : right;
}

Tactic Tank(PlayerbotAI* ai, Creature* target, Creature* boss, Raid const& raid, Platform const& field)
{
    Player* bot = ai->GetBot();
    bool spark = target->GetEntry() == Spark;
    bool fragments = target->GetEntry() == Fragment;
    if (target->GetVictim() != bot)
    {
        if (fragments && field.nearby >= 2)
            if (Tactic pack = HandleSwarm(ai, field.nearby, nullptr); pack.response == Response::Cast)
                return pack;
        if (Tactic taunt = CastAvailable(ai, target, { 355, 62124, 56222, 6795 }); taunt.response == Response::Cast)
            return taunt;
        if (Tactic tag = CastAvailable(ai, target, { 31935, 57755, 16857, 45477, 20271, 23922, 35395, 33878, 49998 });
            tag.response == Response::Cast)
            return tag;
    }

    if (bot->HealthBelowPct(55) || (spark && field.rage >= 5) || EncounterAura(boss, Superheated))
        if (Tactic cd = TankCooldown(ai, bot->HealthBelowPct(40) || EncounterAura(boss, Superheated));
            cd.response == Response::Cast)
            return cd;

    if (fragments && field.nearby >= 2)
    {
        Player* victim = target->GetVictim() && target->GetVictim() != bot ? target->GetVictim()->ToPlayer() : nullptr;
        if (Tactic swarm = HandleSwarm(ai, field.nearby, victim); swarm.response == Response::Cast)
            return swarm;
    }
    // A solo tank keeps the Spark parked while tagging stray Fragments.
    if (fragments && !raid.off && field.spark)
        return Tactic::Focus(field.spark);
    if (bot->GetVictim() != target)
        return Tactic::Focus(target);

    if (target->GetVictim() != bot && !bot->IsWithinMeleeRange(target))
    {
        if (Tactic close = field.Approach(bot, *target, 2.0f); close.response == Response::Move)
            return close;
    }
    else if (spark)
    {
        // Take the Spark to the flank closest to its tank. Keep the
        // twelve-yard Immolation clear of the middle and both feet.
        float axis = Center.GetAngle(bot);
        if (bot->GetExactDist2d(Center) < 5.0f)
            axis = Center.GetAngle(target);
        Position mark = Offset(Center, axis, 31.0f);
        if (mark.GetExactDist2d(boss) < 23.0f)
        {
            float angle = Center.GetAngle(boss);
            mark = Offset(Center, angle + (Bearing(axis - angle) < 0 ? -1.2f : 1.2f), 31.0f);
        }
        if (Tactic kite = field.Approach(bot, mark, 4.0f); kite.response == Response::Move)
            return kite;
    }
    else if (fragments)
    {
        Position mark = Offset(*boss, boss->GetOrientation(), 3.0f);
        if (Tactic gather = field.Approach(bot, mark, 6.0f); gather.response == Response::Move)
            return gather;
    }
    else if (!bot->IsWithinMeleeRange(boss))
        if (Tactic close = field.Approach(bot, *boss, 3.0f); close.response == Response::Move)
            return close;
    return Tactic::Focus(target);
}

Tactic Heal(PlayerbotAI* ai, Raid const& raid, Creature* boss, bool burn)
{
    Player* bot = ai->GetBot();
    Player* patient = nullptr;
    unsigned injured = 0;
    float worst = 0.0f;
    for (Player* player : raid.players)
    {
        if (player->HealthAbovePct(90) || !bot->IsWithinDistInMap(player, 40.0f) || !bot->IsWithinLOSInMap(player))
            continue;

        if (player->HealthBelowPct(78))
            ++injured;
        float urgency = 100.0f - player->GetHealthPct();
        if (player == raid.main || player == raid.off)
            urgency += 10.0f;
        if (urgency > worst)
        {
            patient = player;
            worst = urgency;
        }
    }

    if (patient && worst > 55.0f)
        return HealFocusedTarget(ai, patient, true);
    if (injured >= 3)
    {
        if (burn && injured >= 5 && Casting(boss) != Stomp)
            if (Tactic cd = CastAvailable(ai, bot, { 740, 64843, 31884 }); cd.response == Response::Cast)
                return cd;
        if (Tactic group = CastAvailable(ai, patient, { 48438, 34861, 1064, 596, 82327 }); group.response == Response::Cast)
            return group;
    }
    if (patient)
        return HealFocusedTarget(ai, patient, burn);
    return {};
}

Tactic Drive(PlayerbotAI* ai, Creature* target)
{
    // Use direct damage while turning. Long dots and cleaving both feet
    // keep the gauge moving in the old direction after a switch.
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

Tactic Formation(Player* bot, Platform const& field, Creature* boss, Creature* target, bool ranged, bool burn)
{
    if (burn)
    {
        float angle = boss->GetAngle(Center);
        Position stack = Offset(*boss, angle, bot->getClass() == CLASS_HUNTER ? 19.0f : 8.0f);
        return field.Approach(bot, stack, 4.0f);
    }

    if (IsHealer(bot))
    {
        Position mark = Offset(Center, Center.GetAngle(boss), 8.0f);
        return field.Approach(bot, mark, 10.0f);
    }

    if (!ranged)
    {
        if (target != field.urgent && bot->GetExactDist2d(boss) > 14.0f)
            return field.Approach(bot, Offset(*boss, boss->GetOrientation(), 4.0f), 5.0f);
        if (!bot->IsWithinMeleeRange(target))
            return field.Approach(bot, *target, 2.0f);
        return {};
    }

    float distance = bot->GetExactDist2d(target);
    float reach = target->GetCombatReach();
    if (bot->getClass() == CLASS_HUNTER && distance < reach + 7.0f)
        return field.Approach(bot, Offset(*target, target->GetAngle(Center), reach + 11.0f), 2.0f);
    if (distance > reach + 28.0f || (bot->GetExactDist2d(Center) > 30.0f && bot->getClass() != CLASS_HUNTER))
        return field.Approach(bot, Offset(*target, target->GetAngle(Center),
            std::min(reach + 21.0f, target->GetExactDist2d(Center))), 5.0f);
    return {};
}
}

bool BlockRhyolithAction(Player* bot, Action* action, Tactic const& tactic)
{
    auto* cast = dynamic_cast<CastSpellAction*>(action);
    if (!cast)
        return false;

    std::string const spell = cast->getSpell();
    if (IsTank(bot) && (spell == "battle stance" || spell == "berserker stance" || spell == "cat form" ||
        spell == "unholy presence" || spell == "frost presence"))
        return true;
    if (bot->GetInstanceScript()->GetCreature(LeftFoot) && (spell == "rapid fire" || spell == "arcane power" ||
        spell == "icy veins" || spell == "adrenaline rush" || spell == "recklessness" || spell == "avenging wrath"))
        return true;
    // The two feet and body always look like an AoE pack to class
    // strategies. Hitting both feet equally cancels the steering input.
    if (tactic.response == Response::Focus && tactic.target.GetEntry() != Fragment &&
        (spell == "multi-shot" || spell == "blade flurry" || spell == "cleave" || spell == "divine storm" ||
         spell == "chain lightning" || spell == "thunder clap" || spell == "avenger's shield" ||
         spell == "swipe" || spell == "howling blast" || spell == "whirlwind" || spell == "consecration" ||
         spell == "death and decay" || spell == "heart strike" || spell == "hammer of the righteous" ||
         spell == "seed of corruption" || spell == "rain of fire" || spell == "blizzard" || spell == "flamestrike" ||
         spell == "arcane explosion" || spell == "fan of knives" || spell == "holy wrath" || spell == "blood boil" ||
         spell == "mind sear" || spell == "hurricane" || spell == "earthquake"))
        return true;
    if (tactic.response == Response::Focus)
        if (Unit* target = cast->GetTarget(); target && bot->IsHostileTo(target) && target->GetGUID() != tactic.target)
            return true;
    return false;
}

Tactic HandleLordRhyolith(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!instance || bot->GetMapId() != 720 || bot->GetMap()->IsHeroic() || instance->GetBossState(Rhyolith) != IN_PROGRESS ||
        !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) || ai->HasStrategy("stay", ai->GetState()) ||
        bot->GetExactDist2d(Center) > 65.0f)
        return {};

    Creature* boss = instance->GetCreature(Rhyolith);
    if (!boss || !boss->IsAlive() || !boss->IsAIEnabled())
        return {};

    Raid raid(bot);
    Platform field(bot, raid);
    if (Tactic escape = Avoid(bot, field.danger, &Center, SafeRadius, 5.0f); escape.response == Response::Move)
        return escape;

    bool burn = boss->GetEntry() == Exposed;
    if (burn)
    {
        if (bot == raid.main)
            return Tank(ai, boss, boss, raid, field);
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;
    }
    else
    {
        if (field.spark && bot == (raid.off ? raid.off : raid.main))
        {
            if (field.looseSpark)
                return Tank(ai, field.looseSpark, boss, raid, field);
            if (!raid.off && field.loose)
                return Tank(ai, field.loose, boss, raid, field);
            return Tank(ai, field.spark, boss, raid, field);
        }
        if (bot == raid.main && field.urgent)
            return Tank(ai, field.loose ? field.loose : field.urgent, boss, raid, field);
    }

    if (IsHealer(bot))
    {
        if (Tactic heal = Heal(ai, raid, boss, burn); heal.response == Response::Cast)
            return heal;
        if (Tactic move = Formation(bot, field, boss, nullptr, true, burn); move.response == Response::Move)
            return move;
        // On a quiet platform healers can help with a sharp turn. Keep
        // mana and the next heal available as soon as anyone takes damage.
        if (burn || !raid.healthy || bot->GetPower(POWER_MANA) < bot->GetMaxPower(POWER_MANA) * 3 / 4 || Casting(boss) == Stomp)
            return Tactic::Hold();
    }

    Creature* target = boss;
    bool urgentTurn = false;
    if (!burn)
    {
        Creature* left = instance->GetCreature(LeftFoot);
        Creature* right = instance->GetCreature(RightFoot);
        if (!left || !right || !left->IsAlive() || !right->IsAlive())
            return Tactic::Hold();

        target = Steer(boss, left, right, field, ai, raid);
        if (IsHealer(bot))
        {
            if (Tactic assist = CastAvailable(ai, target, { 585, 403, 5176 }); assist.response == Response::Cast)
                return assist;
            return Tactic::Hold();
        }
        // Keep steering through add waves. Commit the rest of the
        // ranged team at five stacks or before an imminent Meltdown.
        if (raid.atRange)
        {
            bool help = raid.slot % 3 == 1 || raid.ranged == 1;
            float lookAhead = boss->HasAura(BurningFeet) ? 32.0f : 22.0f;
            float projected = Offset(*boss, boss->GetOrientation(), lookAhead).GetExactDist2d(Center);
            // Even a fully enraged Spark can wait for a safe heading.
            // Keep the add team working, but recall the other ranged
            // players before the turn becomes impossible at the rim.
            urgentTurn = !help && projected > 35.0f && projected > boss->GetExactDist2d(Center);
            if (!urgentTurn)
            {
                if (field.urgent && (field.meltdown < 12000 || (help && field.fragments > 2 && field.rage < 5)))
                    target = field.urgent;
                else if (field.spark && (field.rage >= 5 || help || raid.slot % 3 == 2))
                    target = field.spark;
                else if (field.urgent && help)
                    target = field.urgent;
            }
        }
        else if (field.urgent && !raid.ranged && !IsTank(bot) && field.meltdown < 14000)
            target = field.urgent;
    }

    if (bot->GetVictim() != target)
    {
        Tactic focus = Tactic::Focus(target);
        if (urgentTurn)
            if (Spell* channel = bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
                focus.interruptCast = channel->GetRemainingCastTime() > 1000 && !channel->GetSpellInfo()->IsPositive();
        return focus;
    }
    if (Tactic move = Formation(bot, field, boss, target, raid.atRange, burn); move.response == Response::Move)
        return move;

    if (burn)
    {
        if (Tactic burst = BurstDamage(ai, boss); burst.response == Response::Cast)
            return burst;
    }
    else if (target == field.urgent && field.fragments >= 2)
    {
        if (Tactic cleave = CastAvailable(ai, target, { 2643, 48045, 421 }); cleave.response == Response::Cast)
            return cleave;
        if (raid.atRange && field.fragments >= 3 && field.meltdown > 4000 && target->GetVictim() == raid.main)
            if (Tactic area = CastAvailable(ai, target, { 10, 5740, 16914, 61882 }); area.response == Response::Cast)
                return { Response::Cast, target->GetPosition(), {}, area.spellId };
        if (Tactic cleave = HandleSwarm(ai, field.nearby, nullptr); cleave.response == Response::Cast)
            return cleave;
    }
    else if (target != field.urgent && (!raid.atRange || !bot->isMoving()))
        if (Tactic drive = Drive(ai, target); drive.response == Response::Cast)
            return drive;

    return Tactic::Focus(target);
}
}
