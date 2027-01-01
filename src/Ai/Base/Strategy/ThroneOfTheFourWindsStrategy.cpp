/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "DBCStores.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "ScriptMgr.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "TemporarySummon.h"
#include "Vehicle.h"
#include <algorithm>
#include <cmath>
#include <iterator>

namespace CataclysmDungeons
{
namespace
{
using Platform = ConclaveRotation::Platform;
using enum Platform;
enum InstanceData : uint32 { Conclave = 0, Alakir = 1, Anshal = 2, Nezir = 3, Rohash = 4, JetsClosed = 15 };
constexpr uint32 CouncilBoss[] = { 0, Anshal, Nezir, Rohash };
constexpr uint32 JetStream = 84610;
constexpr uint32 Slipstream = 47066;
constexpr uint32 EyeOfTheStorm = 82724;
constexpr uint32 LightningRod = 89668;
constexpr uint32 LightningRodActive = 89666;
constexpr uint32 SoothingBreeze = 46246;
constexpr float PatchClearance = 11.5f; // Ten-yard field plus room for a player.
constexpr uint32 IcePatch = 46186;
constexpr uint32 RavenousCreeper = 45812;
constexpr uint32 Zephyr = 84651;
constexpr uint32 ToxicSpores = 86281;
constexpr uint32 WindChill = 84645;
constexpr uint32 Permafrost = 86082;
constexpr uint32 WindBlast = 86193;
constexpr uint32 WindBlastChannel = 85480;
constexpr uint32 WindBlastTrigger = 0;

Position const Platforms[] =
{
    { -287.8f, 816.7f, 199.57f }, { -48.0f, 1053.4f, 199.57f },
    { 189.4f, 812.6f, 199.57f }, { -51.5f, 576.2f, 199.57f }
};

// The first pad on each island leads clockwise, the second counterclockwise.
constexpr uint32 Pads[][2] = { { 6274, 6290 }, { 6276, 6275 }, { 6278, 6277 }, { 6280, 6279 } };

Platform Island(Player* player)
{
    for (uint8 i = 0; i < std::size(Platforms); ++i)
        if (player->GetExactDist2d(Platforms[i]) < 84.0f)
            return Platform(i);

    return Outside;
}

// Reserve the player's starting position once. Following their current
// position would reshuffle the raid every time they take a jet stream.
void Assign(ConclaveRotation& plan, Player* bot, Player* leader, Platform lead)
{
    Group* group = bot->GetGroup();
    uint8 role = group->GetLfgRoles(bot->GetGUID());
    uint8 leadRole = group->GetLfgRoles(leader->GetGUID());
    if (role & lfg::PLAYER_ROLE_TANK)
    {
        plan.job = ConclaveRotation::Relief;
        if ((leadRole & lfg::PLAYER_ROLE_TANK) && (lead == North || lead == West))
            plan.home = lead == North ? West : North;
        else
            plan.home = (group->GetMemberFlags(bot->GetGUID()) & MEMBER_FLAG_MAINTANK) ? West : North;
        return;
    }

    // Use the fixed roster order within each priority. A death or a player
    // in flight must not renumber the remaining squads.
    std::vector<Player*> members;
    bool healer = role & lfg::PLAYER_ROLE_HEALER;
    uint8 job = healer ? lfg::PLAYER_ROLE_HEALER : lfg::PLAYER_ROLE_DAMAGE;
    for (Group::MemberSlot const& slot : group->GetMemberSlots())
        if ((slot.roles & job) && slot.guid != leader->GetGUID())
            if (Player* member = bot->GetMap()->GetPlayer(slot.guid))
                members.push_back(member);

    if (healer)
    {
        // Prefer a druid to stay through Hurricane. The first two remaining
        // healers rotate with the tanks. Extra healers join the storm soak.
        bool playerHeals = leadRole & lfg::PLAYER_ROLE_HEALER;
        if (!(playerHeals && lead == East) && !members.empty())
        {
            auto anchor = std::find_if(members.begin(), members.end(),
                [](Player* member) { return member->getClass() == CLASS_DRUID; });
            if (anchor == members.end())
                anchor = std::prev(members.end());
            if (*anchor == bot)
            {
                plan.home = East;
                plan.job = ConclaveRotation::Anchor;
                return;
            }
            members.erase(anchor);
        }
        size_t index = std::find(members.begin(), members.end(), bot) - members.begin();
        for (Platform island : { West, North })
        {
            if (playerHeals && lead == island)
                continue;
            if (!index)
            {
                plan.home = island;
                plan.job = ConclaveRotation::Relief;
                return;
            }
            --index;
        }
        plan.home = index % 2 ? East : West;
        return;
    }

    // A spare damage dealer goes west for Nurture. Put casters and hunters
    // there first and melee on Rohash, who needs no tank.
    std::stable_partition(members.begin(), members.end(),
        [](Player* member) { return PlayerbotAI::IsRanged(member, true); });
    bool playerDps = (leadRole & lfg::PLAYER_ROLE_DAMAGE) && (lead == West || lead == East);
    size_t west = (members.size() + playerDps + 1) / 2;
    if (playerDps && lead == West)
        --west;
    plan.home = size_t(std::find(members.begin(), members.end(), bot) - members.begin()) < west ? West : East;
}

Platform Assignment(PlayerbotAI* ai, Player* leader, InstanceScript* raid, bool fighting)
{
    auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
    if (!trigger)
        return Outside;

    Player* bot = ai->GetBot();
    ConclaveRotation& plan = trigger->GetConclaveRotation();
    ObjectGuid anshal = raid->GetObjectGuid(Anshal);
    if (!fighting || plan.home == Entrance || plan.anshal != anshal || plan.instance != bot->GetInstanceId())
    {
        plan = {};
        Assign(plan, bot, leader, Island(leader));
        plan.instance = bot->GetInstanceId();
        plan.anshal = anshal;
    }

    if (!fighting)
        return plan.home;

    Creature* nezir = raid->GetCreature(Nezir);
    // This core caps wind energy at 90. The bridges close at full energy
    // and stay closed while it drains. Swap each pair once per cycle.
    bool storm = nezir && nezir->GetHealth() > 1 &&
        (raid->GetData(JetsClosed) || nezir->GetPowerPct(POWER_MANA) >= 80.0f);
    if (storm && !plan.storm && plan.job == ConclaveRotation::Relief)
        plan.home = plan.home == West ? North : West;
    plan.storm = storm;
    return storm && plan.job == ConclaveRotation::Wing ? North : plan.home;
}

Position OnRing(Position const& center, float angle, float distance)
{
    return { center.GetPositionX() + distance * std::cos(angle),
        center.GetPositionY() + distance * std::sin(angle), Platforms[West].GetPositionZ() };
}

Tactic PathToPad(Player* bot, Platform from, Position const& pad)
{
    // The direct line to the jet can cross a moving tornado. Pass to
    // either side and re-evaluate its actual position on the next update.
    if (from == East)
    {
        std::vector<Hazard> tornadoes;
        AddHazards(bot, tornadoes, 46207, 7.0f);
        if (!ClearApproach(*bot, pad, tornadoes))
        {
            float angle = bot->GetAngle(pad);
            for (float turn : { 0.65f, -0.65f, 1.2f, -1.2f, 1.7f, -1.7f })
            {
                Position point = OnRing(*bot, angle + turn, 12.0f);
                if (point.GetExactDist2d(Platforms[from]) < 50.0f && ClearApproach(*bot, point, tornadoes))
                    return Tactic::Dodge(point);
            }
            if (Tactic avoid = Avoid(bot, tornadoes, &Platforms[from], 50.0f, 4.0f); avoid.response == Response::Move)
                return avoid;
        }
    }
    return Tactic::Dodge(pad);
}

// The last ten yards before the jet are outside the platform check.
// Let the chilled tank leave first. Keep Anshal and any surviving adds
// on the western tank while the replacement is crossing.
Tactic CoverSwap(PlayerbotAI* ai, Platform from, Position const& launch, Creature* nezir)
{
    Player* bot = ai->GetBot();
    uint32 energy = nezir->GetPower(POWER_MANA);
    bool const cover = from == West && IsTank(bot) && energy < 82;
    if (!cover && !(IsHealer(bot) && energy < 87))
        return {};

    // Detours and Ice Patch slows reduce the time we can safely wait.
    float seconds = float(nezir->GetMaxPower(POWER_MANA) - energy);
    if (bot->GetExactDist2d(launch) >= (seconds - 1.0f) * bot->GetSpeed(MOVE_RUN))
        return {};

    if (cover && bot->HealthBelowPct(50))
        if (Tactic cd = TankCooldown(ai, true); cd.response != Response::None)
            return cd;

    float clearance = PatchClearance;
    if (cover)
        if (Creature* anshal = nezir->GetInstanceScript()->GetCreature(Anshal))
            clearance += anshal->GetMeleeRange(bot) + 2.0f;
    std::vector<Hazard> fields;
    AddHazards(bot, fields, from == West ? SoothingBreeze : IcePatch, clearance);
    float heading = Platforms[from].GetAngle(launch);
    for (float offset : { 0.0f, 0.28f, -0.28f, 0.52f, -0.52f, 0.75f, -0.75f })
    {
        Position wait = OnRing(Platforms[from], heading + offset, cover ? 47.0f : 61.0f);
        if (std::any_of(fields.begin(), fields.end(), [&](Hazard const& field)
            { return wait.GetExactDist2d(field.center) < field.radius; }))
            continue;
        if (bot->GetExactDist2d(wait) > 1.5f)
            return Tactic::Dodge(wait);

        if (cover)
        {
            if (Tactic cd = TankCooldown(ai, bot->HealthBelowPct(60)); cd.response != Response::None)
                return cd;
        }
        else if (bot->HealthBelowPct(65))
        {
            if (Tactic heal = HealFocusedTarget(ai, bot, true); heal.response != Response::None)
                return heal;
        }
        return Tactic::Hold();
    }
    return {};
}

Tactic Cross(PlayerbotAI* ai, InstanceScript* raid, Platform from, Platform to)
{
    Player* bot = ai->GetBot();
    if (raid->GetData(JetsClosed) || bot->HasAura(JetStream))
        return Tactic::Hold();

    bool clockwise = (to + 4 - from) % 4 <= 2;
    if (from == East && to == West)
        clockwise = false; // Cross via Nezir.
    AreaTriggerEntry const* pad = sAreaTriggerStore.LookupEntry(Pads[from][clockwise ? 0 : 1]);
    if (!pad)
        return Tactic::Hold();

    Position launch(pad->Pos.X, pad->Pos.Y, Platforms[from].GetPositionZ());
    if ((from == North && to == West) || (from == West && to == North))
        if (Creature* nezir = raid->GetCreature(Nezir); nezir && nezir->GetPowerPct(POWER_MANA) >= 80.0f)
            if (Tactic wait = CoverSwap(ai, from, launch, nezir); wait.response != Response::None)
                return wait;

    return PathToPad(bot, from, launch);
}

// Anshal can still melee a player standing outside the ten-yard field.
// Finish the pull a full melee reach past the rim, including when the
// field was dropped on a Creeper that is following the tank.
Tactic PullClear(Player* tank, Creature* boss, Platform island, std::vector<Hazard> const& fields)
{
    for (Hazard const& field : fields)
    {
        auto covered = [&](Unit const* unit)
        {
            return unit->GetVictim() == tank && unit->GetExactDist2d(field.center) < field.radius;
        };
        if (!covered(boss) && (island != West || std::none_of(tank->getAttackers().begin(), tank->getAttackers().end(),
            [&](Unit const* attacker) { return attacker->GetEntry() == RavenousCreeper && covered(attacker); })))
            continue;

        float const reach = boss->GetMeleeRange(tank);
        float const distance = field.radius + reach + 2.0f;
        if (tank->GetExactDist2d(field.center) >= distance - 0.5f)
            return Tactic::Hold();

        // Prefer running straight out. Turn towards the interior when the
        // direct exit would run onto a launching pad or through a second patch.
        // Never turn Anshal back through Breeze to reach a pad. Nezir's
        // tank has to cross first, so exit late ice patches toward the jet.
        float const start = island == North && boss->GetPower(POWER_MANA) >= 54
            ? field.center.GetAngle(Platforms[West]) : field.center.GetAngle(tank);
        for (int i = 0; i < 16; ++i)
        {
            float angle = start + (i % 2 ? (i + 1) / 2 : -i / 2) * float(M_PI) / 8.0f;
            Position point = OnRing(field.center, angle, distance);
            if (point.GetExactDist2d(Platforms[island]) > 40.0f ||
                std::any_of(fields.begin(), fields.end(), [&](Hazard const& other)
                {
                    return &other != &field && point.GetExactDist2d(other.center) < other.radius + reach;
                }))
                continue;

            return Tactic::Dodge(point);
        }
    }
    return {};
}

// Stay on the disk even if the target is at the rim. An indirect
// approach around a patch is preferable to running through its center.
Tactic Approach(Player* bot, Platform island, Unit* target, float distance, float angle,
    std::vector<Hazard> const& hazards)
{
    Tactic fallback = Tactic::Hold();
    for (int i = 0; i < 16; ++i)
    {
        float offset = (i % 2 ? (i + 1) / 2 : -i / 2) * float(M_PI) / 8.0f;
        Position point = OnRing(*target, angle + offset, distance);
        if (point.GetExactDist2d(Platforms[island]) > 40.0f ||
            std::any_of(hazards.begin(), hazards.end(), [&](Hazard const& h)
            {
                return point.GetExactDist2d(h.center) < h.radius;
            }))
            continue;

        if (ClearApproach(*bot, point, hazards))
            return Tactic::Move(point);
        if (fallback.response == Response::Hold)
            fallback = Tactic::Move(point);
    }
    return fallback;
}

Tactic AvoidWindBlast(Player* bot, Creature* rohash, std::vector<Hazard> const& hazards)
{
    // Wind Blast follows the moving world trigger, not Rohash's victim.
    // Move off the nearest edge. Run ahead of the clockwise sweep if it
    // has not reached us yet, so we never cut through the moving wall.
    Creature* trigger = ObjectAccessor::GetCreature(*rohash, rohash->AI()->GetGUID(WindBlastTrigger));
    if (!trigger || (!trigger->HasAura(WindBlast) && !trigger->HasAura(WindBlastChannel) && Casting(rohash) != WindBlast))
        return {};

    float direction = rohash->GetAngle(trigger);
    float relative = std::remainder(rohash->GetAngle(bot) - direction, 2.0f * float(M_PI));
    if (relative > 1.0f || relative < -1.5f)
        return {};

    float side = relative < -0.2f ? -1.0f : 1.0f;
    for (float offset : { 2.1f, 2.5f, 2.9f })
    {
        Position point = OnRing(*rohash, direction + side * offset, 13.0f);
        if (ClearApproach(*bot, point, hazards))
            return Tactic::Dodge(point);
    }
    return Tactic::Dodge(OnRing(*rohash, direction + side * 2.1f, 13.0f));
}

// Pick up loose adds before they pile onto a healer. Keep attacking
// Anshal between taunts and use the tank's area threat on the pack.
Tactic PickUpCreepers(PlayerbotAI* ai, std::vector<Creature*> const& creepers)
{
    Player* tank = ai->GetBot();
    uint32 nearby = 0;
    Creature* loose = nullptr;
    for (Creature* add : creepers)
    {
        if (add->GetExactDist2d(tank) < 9.0f)
            ++nearby;
        if (Unit* victim = add->GetVictim(); victim && victim != tank && victim->IsPlayer())
            if (!loose || IsHealer(victim->ToPlayer()))
                loose = add;
    }
    if (Tactic area = HandleSwarm(ai, nearby, loose ? loose->GetVictim()->ToPlayer() : nullptr);
        area.response != Response::None)
        return area;
    if (loose)
        return CastAvailable(ai, loose, { 355, 6795, 62124, 56222, 49576 });
    return {};
}

Tactic BurnCreepers(PlayerbotAI* ai, Creature* target, std::vector<Creature*> const& creepers)
{
    Player* bot = ai->GetBot();
    if (bot->GetVictim() != target || std::count_if(creepers.begin(), creepers.end(),
        [target](Creature* add) { return add->GetExactDist2d(target) < 8.0f; }) < 2)
        return {};

    if ((bot->getClass() == CLASS_MAGE || bot->getClass() == CLASS_WARLOCK) && bot->GetDistance(target) < 35.0f)
        for (uint32 spell : { 11113, 30283, 10, 5740 }) // Blast Wave, Shadowfury, Blizzard, Rain of Fire
            if (bot->HasSpell(spell) && ai->CanCastSpell(spell, target->GetPositionX(), target->GetPositionY(), target->GetPositionZ()))
                return { Response::Cast, target->GetPosition(), {}, spell };

    return CastAvailable(ai, target, { 2643, 421 }); // Multi-Shot, Chain Lightning
}

Tactic HealPlatform(PlayerbotAI* ai, InstanceScript* raid, Platform current, Creature* boss, bool addsAlive,
    std::vector<Hazard> const& hazards)
{
    Player* bot = ai->GetBot();
    // A tank can cover almost half the platform to escape Breeze.
    // Stay in healing range even while the raid leader is on another island.
    if (addsAlive && !bot->getAttackers().empty())
        if (Tactic fade = CastAvailable(ai, bot, { 586 }); fade.response != Response::None)
            return fade;
    if (bot->HealthBelowPct(55))
        if (Tactic save = HealFocusedTarget(ai, bot, true); save.response != Response::None)
            return save;

    Unit* victim = boss->GetVictim();
    if (current == West && raid->GetData(JetsClosed))
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
            if (member.roles & lfg::PLAYER_ROLE_TANK)
                if (Player* tankOnDuty = bot->GetMap()->GetPlayer(member.guid);
                    tankOnDuty && tankOnDuty->IsAlive() && Island(tankOnDuty) == West)
                {
                    victim = tankOnDuty;
                    break;
                }
    // Top up the returning squad between storms. A more injured player
    // across the gap must not monopolize the healer's target selection.
    Player* patient = nullptr;
    if (victim && victim->IsPlayer() && victim->IsAlive() && victim != bot &&
        victim->GetExactDist2d(Platforms[current]) < 65.0f)
    {
        if (bot->GetExactDist2d(victim) > 35.0f)
            return Approach(bot, current, victim, 22.0f, victim->GetAngle(bot), hazards);
        if (victim->HealthBelowPct(75) && bot->HealthAbovePct(45))
            patient = victim->ToPlayer();
    }
    if (!patient || patient->HealthAbovePct(55))
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
            if (Player* ally = bot->GetMap()->GetPlayer(member.guid); ally && ally->IsAlive() &&
                !ally->GetVehicle() && bot->IsWithinDistInMap(ally, 37.0f) && ally->HealthBelowPct(70) &&
                (!patient || ally->GetHealthPct() < patient->GetHealthPct()))
                patient = ally;

    // A shaman changes tanks during the swap. Earth Shield must follow
    // the local tank, and repeated Greater Healing Waves on light damage
    // exhaust the healer before the next Nurture.
    if (bot->getClass() == CLASS_SHAMAN && (!patient || patient->HealthAbovePct(45)))
    {
        if (!bot->HasAura(52127))
            if (Tactic water = CastAvailable(ai, bot, { 52127 }); water.response != Response::None)
                return water;
        if (victim && victim->IsPlayer() && IsTank(victim->ToPlayer()) && !victim->HasAura(974, bot->GetGUID()))
            if (Tactic shield = CastAvailable(ai, victim, { 974 }); shield.response != Response::None)
                return shield;
        if (bot->GetPowerPct(POWER_MANA) < 65.0f)
            if (Tactic tide = CastAvailable(ai, bot, { 16190 }); tide.response != Response::None)
                return tide;
        // The damage buff persists after the jets reopen. A tank still
        // taking empowered hits needs the full emergency rotation.
        if (patient && !(addsAlive && EncounterAura(boss, Zephyr) && IsTank(patient)))
            if (Tactic wave = CastAvailable(ai, patient, { 61295, 331 }); wave.response != Response::None)
                return wave;
    }

    if (patient)
        if (Tactic heal = HealFocusedTarget(ai, patient, current == North || addsAlive); heal.response != Response::None)
            return heal;
    if (bot->GetExactDist2d(Platforms[current]) > 41.0f)
        return Approach(bot, current, boss, 22.0f, boss->GetAngle(bot), hazards);
    return Tactic::Hold();
}

Tactic Council(PlayerbotAI* ai, Player* leader, InstanceScript* raid)
{
    Player* bot = ai->GetBot();
    Platform current = Island(bot);
    Platform lead = Island(leader);
    bool fighting = raid->GetBossState(Conclave) == IN_PROGRESS;
    if (!fighting && lead == Entrance && current == Entrance)
        return {};
    if (current == Outside || (!fighting && (lead == Outside || lead == Entrance)))
        return Tactic::Hold();

    Platform assigned = Assignment(ai, leader, raid, fighting);
    if (assigned == Outside)
        return Tactic::Hold();

    Creature* boss = raid->GetCreature(CouncilBoss[assigned]);
    // Once a boss is gathering strength, help finish a surviving platform.
    if (fighting && boss && boss->GetHealth() == 1)
        for (Platform other : { North, West, East })
            if (Creature* member = raid->GetCreature(CouncilBoss[other]))
                if (member->IsAlive() && member->GetHealth() > 1)
                {
                    assigned = other;
                    boss = member;
                    break;
                }

    if (current != assigned)
        return Cross(ai, raid, current, assigned);
    if (!boss || !boss->IsAlive() || boss->GetHealth() <= 1)
        return Tactic::Hold();

    // Cancel a stale approach to a target on another island, including
    // one that was already running when the encounter took over.
    float x, y, z;
    if (bot->GetMotionMaster()->GetDestination(x, y, z) &&
        (Platforms[current].GetExactDist2d(x, y) > 80.0f || std::abs(z - Platforms[current].GetPositionZ()) > 4.0f))
        return { Response::Stop, {}, {} };

    std::vector<Hazard> hazards;
    if (current == West || current == North)
    {
        // Include patches under the boss even if the tank is already safe.
        std::vector<Creature*> fields;
        bot->GetCreatureListWithEntryInGrid(fields, current == West ? SoothingBreeze : IcePatch, 125.0f);
        for (Creature* field : fields)
            if (field->IsAlive() && field->GetExactDist2d(Platforms[current]) < 65.0f)
                hazards.push_back({ field->GetPosition(), PatchClearance });

        if (IsTank(bot))
        {
            if (boss->GetVictim() && boss->GetVictim() != bot)
                if (Tactic taunt = CastAvailable(ai, boss, { 355, 6795, 62124, 56222 }); taunt.response != Response::None)
                    return taunt;
            if (Tactic pull = PullClear(bot, boss, current, hazards); pull.response != Response::None)
                return pull;
        }
    }
    else
        AddHazards(bot, hazards, 46207, 6.0f);  // Tornado

    std::vector<Creature*> creepers;
    if (current == West && fighting)
    {
        bot->GetCreatureListWithEntryInGrid(creepers, RavenousCreeper, 100.0f);
        std::erase_if(creepers, [bot](Creature* add)
        {
            return !add->IsAlive() || !add->IsInCombat() || !bot->IsValidAttackTarget(add) ||
                add->GetExactDist2d(Platforms[West]) > 65.0f;
        });
        // Fleeing an add that is chasing us indefinitely prevents any cast
        // from completing. Only break casts for the actual spore pulses.
        for (Creature* add : creepers)
            if (add->HasAura(ToxicSpores) || Casting(add) == ToxicSpores)
                hazards.push_back({ add->GetPosition(), 11.5f });
    }

    if (std::any_of(hazards.begin(), hazards.end(), [&](Hazard const& h)
        {
            return bot->GetExactDist2d(h.center) < h.radius;
        }))
        if (Tactic escape = Avoid(bot, hazards, &Platforms[current], 48.0f, 4.0f); escape.response == Response::Move)
            return escape;

    if (!fighting)
    {
        if (bot->GetExactDist2d(Platforms[current]) > 35.0f)
            return Tactic::Move(OnRing(Platforms[current], Platforms[current].GetAngle(bot), 22.0f));
        return Tactic::Hold();
    }

    bool const tank = IsTank(bot);
    bool const healer = IsHealer(bot);
    bool const ranged = !tank && (healer || PlayerbotAI::IsRanged(bot, true));
    if (current == East)
        if (Tactic dodge = AvoidWindBlast(bot, boss, hazards); dodge.response != Response::None)
            return dodge;

    Unit* victim = boss->GetVictim();
    bool const storm = current == North && raid->GetData(JetsClosed);
    if (tank && !creepers.empty() && bot->HealthBelowPct(45))
        if (Tactic cd = TankCooldown(ai, true); cd.response != Response::None)
            return cd;

    // Jet Stream excludes a passenger from platform occupancy for eight
    // seconds, including after landing. Move the tanks into position before
    // 72 energy so their healers can cover that gap and still cross in time.
    if (tank && current != East && !raid->GetData(JetsClosed))
        if (Creature* nezir = raid->GetCreature(Nezir); nezir && nezir->GetHealth() > 1 &&
            nezir->GetPower(POWER_MANA) >= 60 && nezir->GetPowerPct(POWER_MANA) < 80.0f)
        {
            float heading = Platforms[current].GetAngle(Platforms[current == West ? North : West]);
            for (float offset : { 0.0f, 0.42f, -0.42f, 0.7f, -0.7f })
            {
                Position ready = OnRing(Platforms[current], heading + offset, 38.0f);
                if (!ClearApproach(*bot, ready, hazards))
                    continue;
                if (bot->GetExactDist2d(ready) > 2.0f)
                    return Tactic::Move(ready);
                break;
            }

            // An Ice Patch can block every direct approach. Waiting for
            // it to expire leaves Anshal without a replacement during the
            // eight-second transit lockout. Take a short step around it.
            Position staging = OnRing(Platforms[current], heading, 38.0f);
            if (current == North && bot->GetExactDist2d(staging) > 32.0f)
                for (float turn : { 0.65f, -0.65f, 1.1f, -1.1f, 1.32f, -1.32f })
                {
                    Position step = OnRing(*bot, bot->GetAngle(staging) + turn, 12.0f);
                    if (step.GetExactDist2d(Platforms[current]) < 40.0f && ClearApproach(*bot, step, hazards))
                        return Tactic::Move(step);
                }
        }

    // Zephyr empowers every surviving Creeper. Anshal stops attacking
    // during the channel, but the replacement tank is still taking hits.
    if (tank && current == West)
        if (Aura* zephyr = EncounterAura(boss, Zephyr); zephyr && zephyr->GetStackAmount() >= 12)
            if (Tactic cd = TankCooldown(ai, true); cd.response != Response::None)
                return cd;

    if (!creepers.empty() && tank && (victim == bot || raid->GetData(JetsClosed)))
    {
        if (Tactic pickup = PickUpCreepers(ai, creepers); pickup.response != Response::None)
            return pickup;

        // Get loose adds back in range of Thunder Clap / Swipe even
        // when the healer had to leave a field in the other direction.
        for (Creature* add : creepers)
            if (Unit* ally = add->GetVictim(); ally && ally->IsPlayer() && IsHealer(ally->ToPlayer()) &&
                add->GetExactDist2d(bot) > 8.0f && ClearApproach(*bot, *add, hazards))
                return Approach(bot, current, add, 4.0f, add->GetAngle(bot), hazards);
    }

    if (current == North && !tank && victim && victim != bot && !storm)
    {
        float front = boss->GetAngle(victim);
        float relative = std::remainder(boss->GetAngle(bot) - front, 2.0f * float(M_PI));
        if (std::abs(relative) < 0.75f)
        {
            Tactic side = Approach(bot, current, boss, ranged ? 22.0f : 13.0f, front + (relative < 0 ? -1.6f : 1.6f), hazards);
            if (side.response == Response::Move)
                return Tactic::Dodge(side.point);
        }
    }

    if (storm)
    {
        if (bot->GetExactDist2d(boss) > 32.0f)
            return Approach(bot, current, boss, ranged ? 22.0f : 13.0f, boss->GetAngle(bot), hazards);
        if (Tactic haste = PartyHaste(ai); haste.response != Response::None)
            return haste;
        if (!healer && !tank)
            if (Tactic burst = BurstDamage(ai, boss); burst.response != Response::None)
                return burst;
    }

    if (current == North && tank && victim == bot)
        if (Aura* chill = EncounterAura(bot, WindChill); chill && chill->GetStackAmount() >= 4)
            if (Tactic cooldown = TankCooldown(ai, bot->HealthBelowPct(55) || Casting(boss) == Permafrost);
                cooldown.response != Response::None)
                return cooldown;

    if (current == East && ranged && !boss->HasAura(WindBlastChannel) && Casting(boss) != WindBlast &&
        (bot->GetExactDist2d(boss) > 39.0f || bot->GetExactDist2d(boss) < 27.0f))
        return Approach(bot, current, boss, 32.0f, boss->GetAngle(Platforms[North]), hazards);

    // Give ranged players room for Nurture. Stacking on the tank puts
    // everyone in the same Breeze and inside the hunter's minimum range.
    if (current == West && ranged && creepers.empty() && bot->GetExactDist2d(boss) < 19.0f)
        return Approach(bot, current, boss, 27.0f, boss->GetAngle(bot), hazards);

    if (healer)
        return HealPlatform(ai, raid, current, boss, !creepers.empty(), hazards);

    Creature* target = boss;
    if (ranged && !creepers.empty())
    {
        // Burn one add down together instead of splitting damage over five.
        target = *std::min_element(creepers.begin(), creepers.end(), [](Creature* left, Creature* right)
        {
            return left->GetHealth() != right->GetHealth() ? left->GetHealth() < right->GetHealth() :
                left->GetGUID() < right->GetGUID();
        });
    }

    if (ranged)
    {
        if (target != boss && bot->getClass() == CLASS_HUNTER && bot->GetExactDist2d(target) < 10.0f)
            if (Tactic ice = CastAvailable(ai, bot, { 13809 }); ice.response != Response::None)
                return ice;
        if (bot->GetExactDist2d(target) > 29.0f + target->GetCombatReach() ||
            (bot->getClass() == CLASS_HUNTER && bot->IsWithinMeleeRange(target)))
            return Approach(bot, current, target, 24.0f, target->GetAngle(bot), hazards);
        if (target != boss)
            if (Tactic area = BurnCreepers(ai, target, creepers); area.response != Response::None)
                return area;
    }
    else if (!bot->IsWithinMeleeRange(target))
    {
        // Never run back into a patch while waiting for a chasing boss.
        if (victim == bot && target->GetExactDist2d(Platforms[current]) <= 40.0f &&
            !ClearApproach(*bot, *target, hazards))
            return Tactic::Hold();
        return Approach(bot, current, target, bot->GetMeleeRange(target) - 2.0f, target->GetAngle(bot), hazards);
    }

    return Tactic::Focus(target);
}

constexpr uint32 WindBurst = 87770;
constexpr uint32 IceStorm = 46973;
constexpr uint32 LightningStrikeTrigger = 48977;
constexpr uint32 SquallClockwise = 47034;
constexpr uint32 SquallCounterclockwise = 48852;
constexpr uint32 SquallWarning = 87652;
constexpr uint32 SquallActive = 87621;
constexpr uint32 AcidRain = 88290;
constexpr uint32 AcidRainDamage = 88301;
constexpr uint32 Stormling = 47175;
constexpr uint32 Feedback = 87904;
constexpr uint32 LightningCloud = 48190;
constexpr uint32 CloudDamage = 89587;
constexpr float FullCircle = 2.0f * float(M_PI);
constexpr float TankRadius = 35.0f;

struct AlakirPosition
{
    Player* tank;
    bool mainTank;
    bool healer;
    bool ranged;
    float front;
    float spread;
    uint8 healerIndex;
};

// Keep the same sectors even if a player dies, is carried off or takes a
// slipstream late. Distribute healers separately, starting at the main tank.
AlakirPosition Formation(Player* bot, Creature* boss)
{
    Group* group = bot->GetGroup();
    ObjectGuid mainTank;
    uint8 healerIndex = 0;
    uint8 damageIndex = 0;
    for (Group::MemberSlot const& slot : group->GetMemberSlots())
    {
        if ((slot.roles & lfg::PLAYER_ROLE_TANK) && (!mainTank || (slot.flags & MEMBER_FLAG_MAINTANK)))
            mainTank = slot.guid;
    }

    for (Group::MemberSlot const& slot : group->GetMemberSlots())
    {
        if (slot.guid == bot->GetGUID())
            break;
        if (slot.roles & lfg::PLAYER_ROLE_HEALER)
            ++healerIndex;
        else if (slot.roles & lfg::PLAYER_ROLE_DAMAGE)
            ++damageIndex;
    }

    Player* tank = bot->GetMap()->GetPlayer(mainTank);
    bool const main = mainTank == bot->GetGUID();
    bool const healer = IsHealer(bot);
    bool const ranged = healer || (!IsTank(bot) && PlayerbotAI::IsRanged(bot, true));
    float const front = tank && boss->GetExactDist2d(tank) <= 75.0f ? boss->GetAngle(tank) : float(M_PI);
    uint8 const sectors = bot->GetMap()->Is25ManRaid() ? 7 : 3;
    uint8 const index = healer ? healerIndex : IsTank(bot) ? (main ? 0 : 1) : damageIndex + 2;
    float angle = front + FullCircle * (index % sectors) / sectors;
    // The seventh sector shares the healers on either side. Give each
    // successive row of damage dealers a separate spot within its sector.
    if (healer && sectors == 7)
        angle += healerIndex == 5 ? 0.22f : -0.12f;
    else if (!healer && !IsTank(bot))
    {
        if (sectors == 3)
            angle += index / sectors == 1 ? -0.34f : 0.34f;
        else
            angle += index / sectors == 0 ? 0.32f : index / sectors == 1 ? -0.33f : 0.10f;
    }
    return { tank, main, healer, ranged, front, angle, healerIndex };
}

Position PlatformPoint(Creature* boss, float angle, float radius)
{
    Position point = OnRing(*boss, angle, radius);
    point.m_positionZ = boss->GetHomePosition().GetPositionZ();
    return point;
}

Tactic Reposition(Player* bot, Position const& point, float tolerance, bool urgent)
{
    if (bot->GetExactDist(point) > tolerance)
        return { Response::RideWind, point, {}, 0, urgent };
    // A previous dodge may still be carrying us out of the opening.
    float x, y, z;
    if (bot->GetMotionMaster()->GetDestination(x, y, z) && point.GetExactDist(x, y, z) > tolerance)
        return { Response::Stop, {}, {} };
    return {};
}

// The wall is an eight-seat rotating vehicle. The two passengers without
// the warning or damage aura form the opening. Seat order alternates sides,
// so measure their actual radii once the vehicle has turned onto its orbit.
struct Squall
{
    float gap = 0.0f;
    float delta = FullCircle;
    float direction = 0.0f;
};

bool SquallCrossing(Player* bot, Creature* boss, Spell const* burst, Position& point)
{
    float const angle = boss->GetAngle(bot);
    float const radius = boss->GetExactDist2d(bot);
    Squall first, second;
    for (uint32 entry : { SquallClockwise, SquallCounterclockwise })
    {
        std::vector<Creature*> walls;
        boss->GetCreatureListWithEntryInGrid(walls, entry, 85.0f);
        for (Creature* wall : walls)
        {
            Vehicle* vehicle = wall->GetVehicleKit();
            if (!vehicle)
                continue;

            float delta = std::remainder(boss->GetAngle(wall) - angle, FullCircle);
            if (entry == SquallCounterclockwise)
                delta = -delta;
            // A spawning line moves radially for several seconds. Step
            // behind its starting angle while the seats are still turning.
            if (boss->GetExactDist2d(wall) < 48.0f)
            {
                if (std::abs(delta) < 0.30f)
                {
                    float const side = entry == SquallClockwise ? 0.34f : -0.34f;
                    point = PlatformPoint(boss, boss->GetAngle(wall) + side, burst ? 32.0f : TankRadius);
                    return true;
                }
                continue;
            }
            if (delta < -0.16f || delta > 1.4f)
                continue;

            uint8 marked = 0;
            uint8 gaps = 0;
            float gap = 0.0f;
            for (int8 seat = 0; seat < 8; ++seat)
                if (Unit* tornado = vehicle->GetPassenger(seat))
                {
                    if (tornado->HasAura(SquallWarning) || tornado->HasAura(SquallActive))
                        ++marked;
                    else
                    {
                        gap += boss->GetExactDist2d(tornado);
                        ++gaps;
                    }
                }

            if (gaps != 2 || marked != 6)
                continue;
            Squall line{ std::clamp(gap / gaps, 31.0f, 63.0f), delta, entry == SquallClockwise ? -1.0f : 1.0f };
            if (line.delta < first.delta)
                std::swap(first, line);
            if (line.delta < second.delta)
                second = line;
        }
    }

    if (!first.gap)
        return false;

    // The wall travels about 0.14 radians per second. Allow extra time on
    // ice and avoid turning back halfway to the opening during Wind Burst.
    float const run = std::max(bot->GetSpeed(MOVE_RUN), 1.0f);
    float const distance = std::abs(radius - first.gap);
    float const lead = (distance / run + 1.8f) * 0.15f;
    if (first.delta > std::max(burst ? 0.85f : 0.48f, lead))
        return false;

    float heading = angle;
    float const gap = first.gap;
    if (burst && first.delta > 0.16f)
    {
        // Estimate the time to line up, pass through and run back in.
        // Otherwise stay ahead on the inner rim until the knockback.
        float const align = distance / run;
        float const remaining = first.delta - 0.14f * align;
        float const cross = std::max(remaining, 0.0f) / (0.14f + run / gap);
        float const returnTime = std::max(gap - TankRadius, 0.0f) / run;
        if (remaining < 0.08f || align + cross + returnTime + 0.6f > burst->GetRemainingCastTime() / 1000.0f)
        {
            heading += first.direction * std::clamp(0.82f - first.delta, 0.0f, 0.48f);
            point = PlatformPoint(boss, heading, 31.0f);
            return true;
        }
    }
    if (first.delta > 0.0f && distance < 3.0f && (second.delta < 1.0f || burst))
    {
        // Step through early when the next wall is approaching from the
        // opposite side. Leave time to change lanes between openings.
        heading -= first.direction * std::min(0.23f, first.delta + 0.13f);
    }
    point = PlatformPoint(boss, heading, gap);
    return true;
}

Tactic GroundPosition(Player* bot, Creature* boss, float angle, float radius, bool urgent, bool avoidStrike)
{
    float const here = boss->GetAngle(bot);
    if (avoidStrike && boss->AI()->GetGUID(0))
        if (Creature* strike = boss->FindNearestCreature(LightningStrikeTrigger, 15.0f))
        {
            float const facing = strike->GetOrientation();
            float const diff = std::remainder(angle - facing, FullCircle);
            float const side = std::remainder(here - facing, FullCircle);
            urgent = std::abs(side) < 0.58f;
            if (urgent || std::abs(diff) < 0.63f)
                angle = facing + (side < 0 ? -0.68f : 0.68f);
        }

    // Break long chords into steps around the platform. Cutting straight
    // through the inner 25 yards triggers Too Close Knockback.
    float const turn = std::clamp(std::remainder(angle - here, FullCircle), -0.82f, 0.82f);
    Position dest = PlatformPoint(boss, here + turn, radius);
    std::vector<Hazard> ice;
    AddHazards(bot, ice, IceStorm, 7.0f);
    if (ClearApproach(*bot, dest, ice))
        return Reposition(bot, dest, 2.0f, urgent);

    // Escape the ice underfoot, then hold the safe side of the trail
    // until the route back to the assigned spot opens up.
    bool const hit = std::erase_if(ice, [bot](Hazard const& patch)
    {
        return bot->GetExactDist2d(patch.center) < patch.radius;
    }) != 0;
    if (!hit && !urgent && std::abs(boss->GetExactDist2d(bot) - radius) < 2.0f)
        return Reposition(bot, *bot, 2.0f, false);

    if (hit && !urgent && std::abs(turn) < 0.1f && bot->GetExactDist2d(dest) > 9.0f && ClearApproach(*bot, dest, ice))
        return Reposition(bot, dest, 2.0f, true);

    for (float offset : { 0.32f, -0.32f, 0.56f, -0.56f, 0.8f, -0.8f })
    {
        Position side = PlatformPoint(boss, here + offset, radius);
        if (ClearApproach(*bot, side, ice))
            return Reposition(bot, side, 2.0f, hit || urgent);
    }
    return Reposition(bot, urgent || hit ? dest : bot->GetPosition(), 2.0f, hit || urgent);
}

Tactic SustainRaid(PlayerbotAI* ai, AlakirPosition const& slot, uint8 rain)
{
    Player* bot = ai->GetBot();
    Player* patient = nullptr;
    uint8 injured = 0;
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid); ally && ally->IsAlive() &&
            !ally->GetVehicle() && ally->IsWithinDistInMap(bot, 38.0f))
        {
            if (ally->HealthBelowPct(80))
                ++injured;
            if (ally->HealthBelowPct(85) && (!patient || ally->GetHealthPct() < patient->GetHealthPct()))
                patient = ally;
        }

    if (!patient)
        return Tactic::Hold();

    // Use actual Acid Rain stacks, not a timer. Stagger long raid heals
    // while keeping emergency single-target healing available.
    if (rain >= 4 && injured >= 3 && patient->HealthAbovePct(40) &&
        (rain - 4) % (bot->GetMap()->Is25ManRaid() ? 6 : 3) == slot.healerIndex)
        if (Tactic cooldown = CastAvailable(ai, bot, { 740, 64843, 98008, 31821 }); cooldown.response != Response::None)
            return cooldown;

    if (slot.tank && slot.tank->IsAlive() && slot.tank->HealthBelowPct(65) &&
        patient->HealthAbovePct(45) && bot->IsWithinDistInMap(slot.tank, 38.0f))
        patient = slot.tank;
    if (Tactic heal = HealFocusedTarget(ai, patient, rain >= 4); heal.response != Response::None)
        return heal;
    return Tactic::Hold();
}

Creature* StormlingTarget(Player* bot, bool pickup)
{
    std::vector<Creature*> adds;
    bot->GetCreatureListWithEntryInGrid(adds, Stormling, 140.0f);
    Creature* target = nullptr;
    for (Creature* add : adds)
    {
        if (!add->IsAlive() || !add->IsInCombat() || !bot->IsValidAttackTarget(add))
            continue;
        if (pickup && add->GetVictim() != bot)
            return add;
        if (!target || add->GetHealth() < target->GetHealth())
            target = add;
    }
    return target;
}

Tactic FightOnPlatform(PlayerbotAI* ai, Creature* boss, bool fighting)
{
    Player* bot = ai->GetBot();
    AlakirPosition slot = Formation(bot, boss);
    bool const storm = EncounterAura(boss, AcidRain) != nullptr;
    Spell const* burst = Casting(boss) == WindBurst ? boss->GetCurrentSpell(CURRENT_GENERIC_SPELL) : nullptr;
    bool const offTank = IsTank(bot) && !slot.mainTank;
    bool const tanking = slot.mainTank || (offTank && (!slot.tank || !slot.tank->IsAlive()));
    Creature* add = storm && !tanking && !slot.healer ? StormlingTarget(bot, offTank) : nullptr;
    Creature* target = add ? add : boss;

    // Let attacks and healing continue once lined up with the opening.
    Position safe;
    if (SquallCrossing(bot, boss, burst, safe))
    {
        if (Tactic cross = Reposition(bot, safe, 1.2f, true); cross.response != Response::None)
            return cross;
    }
    else
    {
        float angle = storm ? slot.front : slot.spread;
        float radius = slot.ranged ? 51.0f : TankRadius;
        // Hunters still need room for their minimum shot range.
        if (storm && slot.ranged && bot->getClass() != CLASS_HUNTER)
            radius = 41.0f;
        bool urgent = false;
        if (burst)
        {
            // Run straight in during the cast, leaving room for the knockback.
            angle = boss->GetAngle(bot);
            radius = 32.0f;
            urgent = true;
        }
        else if (tanking)
            urgent = !boss->IsWithinMeleeRange(bot);
        else if (offTank && add)
        {
            if (add->GetVictim() != bot)
            {
                if (Tactic taunt = CastAvailable(ai, add, { 355, 6795, 62124, 56222 }); taunt.response != Response::None)
                    return taunt;
                angle = boss->GetAngle(add);
                radius = std::clamp(boss->GetExactDist2d(add), 31.0f, 62.0f);
            }
            else
            {
                // Pull the five-yard aura off the stack, within healer and ranged reach.
                angle = slot.front + 0.52f;
                radius = 40.0f;
            }
        }
        else if (add && !slot.ranged)
        {
            angle = boss->GetAngle(add);
            radius = std::clamp(boss->GetExactDist2d(add), 31.0f, 62.0f);
        }

        if (Tactic move = GroundPosition(bot, boss, angle, radius, urgent, fighting && !storm && !burst && !tanking);
            move.response != Response::None)
            return move;
    }

    if (!fighting)
        return Tactic::Hold();

    if (tanking && boss->GetVictim() != bot)
        if (Tactic taunt = CastAvailable(ai, boss, { 355, 6795, 62124, 56222 }); taunt.response != Response::None)
            return taunt;

    Aura* acid = EncounterAura(bot, AcidRainDamage);
    uint8 const rain = acid ? acid->GetStackAmount() : 0;
    if (IsTank(bot) && (bot->HealthBelowPct(45) || (rain >= 4 && bot->HealthBelowPct(75))))
        if (Tactic save = TankCooldown(ai, rain >= 5 || bot->HealthBelowPct(45)); save.response != Response::None)
            return save;

    if (Aura* feedback = EncounterAura(boss, Feedback); storm && feedback && feedback->GetStackAmount() >= 3)
    {
        if (Tactic haste = PartyHaste(ai); haste.response != Response::None)
            return haste;
        if (!add && !slot.healer)
            if (Tactic burn = BurstDamage(ai, boss); burn.response != Response::None)
                return burn;
    }

    if (slot.healer)
        return SustainRaid(ai, slot, rain);

    // Normal Feedback lasts 30 seconds and new Stormlings arrive every
    // 20 seconds, so damage dealers can kill them as soon as they engage.
    return Tactic::Focus(target);
}

// Use the newest cloud to advance the whole raid, including players who
// just returned from a knockback. Clouds fill a horizontal band, so only
// altitude matters. Leave clearance above the permanent bottom cloud.
float FlightHeight(Creature* boss, float altitude)
{
    constexpr float levels[] = { 320.0f, 298.0f, 194.0f, 216.0f, 238.0f };
    std::vector<Creature*> clouds;
    boss->GetCreatureListWithEntryInGrid(clouds, LightningCloud, 240.0f);
    TempSummon* latest = nullptr;
    for (Creature* cloud : clouds)
        if (TempSummon* summon = cloud->ToTempSummon(); summon && (!latest || summon->GetTimer() > latest->GetTimer()))
            latest = summon;

    if (!latest)
        return levels[0];

    size_t last = 0;
    for (size_t i = 1; i < std::size(levels); ++i)
        if (std::abs(latest->GetPositionZ() - levels[i]) < std::abs(latest->GetPositionZ() - levels[last]))
            last = i;

    for (size_t i = 1; i <= std::size(levels); ++i)
    {
        float const height = levels[(last + i) % std::size(levels)];
        // An off-stack player can place a cloud out of sequence. Never
        // cross an older, active layer just to get back on the rotation.
        if (std::none_of(clouds.begin(), clouds.end(), [height, altitude](Creature* cloud)
            {
                float const z = cloud->GetPositionZ();
                return std::abs(z - height) < 14.0f ||
                    (cloud->HasAura(CloudDamage) && (z - height) * (z - altitude) < 0.0f);
            }))
            return height;
    }
    return altitude;
}

Tactic InFlight(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    // The opening vehicle drops the raid west of Al'Akir. Keep that
    // heading even if the leader is blown out or gets Lightning Rod.
    bool const rod = EncounterAura(bot, LightningRod) || EncounterAura(bot, LightningRodActive);
    float const angle = 2.85f + (rod ? 0.96f : 0.0f);
    Position point = PlatformPoint(boss, angle, 35.0f);
    point.m_positionZ = FlightHeight(boss, bot->GetPositionZ());
    if (Tactic fly = Reposition(bot, point, 3.0f, true); fly.response != Response::None)
        return fly;
    return IsHealer(bot) ? SustainRaid(ai, Formation(bot, boss), 0) : Tactic::Focus(boss);
}

Tactic FinalPlatform(PlayerbotAI* ai, Player* leader, InstanceScript* raid)
{
    Player* bot = ai->GetBot();
    Creature* boss = raid->GetCreature(Alakir);
    if (!boss || !boss->IsAlive())
        return {};

    bool const fighting = raid->GetBossState(Alakir) == IN_PROGRESS;
    if (fighting && bot->HasAura(EyeOfTheStorm))
        return InFlight(ai, boss);

    if (!fighting)
    {
        // Only board once the player takes a slipstream or reaches the center.
        if (leader->GetExactDist2d(boss) > 75.0f && !leader->HasAura(87740) &&
            (!leader->GetVehicleBase() || leader->GetVehicleBase()->GetEntry() != Slipstream))
            return Tactic::Hold();
        if (bot->GetExactDist2d(boss) > 75.0f)
        {
            if (Creature* wind = bot->FindNearestCreature(Slipstream, 85.0f))
            {
                if (bot->GetNPCIfCanInteractWith(wind->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
                    return Tactic::SpellClick(wind);
                if (bot->GetExactDist2d(wind) > 5.0f)
                    return Tactic::Move({ wind->GetPositionX(), wind->GetPositionY(), 199.57f });
            }
            return Tactic::Hold();
        }
    }

    // Wait for the initial flight vehicles to release their passengers.
    if (bot->GetExactDist2d(boss) > 75.0f || (fighting && boss->HasReactState(REACT_PASSIVE)))
        return Tactic::Hold();
    return FightOnPlatform(ai, boss, fighting);
}
}

Tactic HandleFourWinds(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Player* leader = ai->GetMaster();
    InstanceScript* raid = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!raid || !group || !group->isRaidGroup() || !leader || leader == bot || !leader->IsInWorld() ||
        !leader->IsInMap(bot) || leader->GetGroup() != group || !group->GetLfgRoles(bot->GetGUID()) ||
        ai->HasStrategy("stay", ai->GetState()))
        return {};

    if (bot->GetVehicle() || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    if (raid->GetBossState(Conclave) != DONE)
    {
        Tactic tactic = Council(ai, leader, raid);
        // These platforms are flat. Pathfinding can select terrain below
        // them, so use the same direct movement as the pad approach.
        if (tactic.response == Response::Move)
        {
            tactic.response = Response::RideWind;
            tactic.point.m_positionZ = Platforms[West].GetPositionZ();
        }
        return tactic;
    }

    return FinalPlatform(ai, leader, raid);
}

bool RideWind(PlayerbotAI* ai, Position const& destination)
{
    Player* bot = ai->GetBot();
    if (bot->GetMapId() != 754 || bot->GetMap()->IsHeroic() || bot->GetVehicle() || !ai->CanMove() ||
        ai->HasStrategy("stay", ai->GetState()) || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return false;

    bool flying = bot->HasAura(EyeOfTheStorm);
    if (!flying)
    {
        Platform current = Island(bot);
        if (current == Outside)
        {
            // The center is lower than the four islands and has no jet pads.
            InstanceScript* raid = bot->GetInstanceScript();
            Creature* boss = raid ? raid->GetCreature(Alakir) : nullptr;
            if (!boss || raid->GetBossState(Conclave) != DONE || bot->GetExactDist2d(boss) > 75.0f ||
                destination.GetExactDist2d(boss) > 68.0f || destination.GetExactDist2d(boss) < 28.0f ||
                std::abs(destination.GetPositionZ() - boss->GetHomePosition().GetPositionZ()) > 1.0f)
                return false;
        }
        else
        {
            if (bot->HasAura(JetStream) && destination.GetExactDist2d(Platforms[current]) > 60.0f)
                return false;
            for (uint32 id : Pads[current])
                if (AreaTriggerEntry const* pad = sAreaTriggerStore.LookupEntry(id))
                    if (destination.GetExactDist2d(pad->Pos.X, pad->Pos.Y) < 1.0f && bot->GetExactDist2d(destination) < 3.0f)
                    {
                        // Discard the approach path so it cannot resume across the gap after landing.
                        bot->GetMotionMaster()->Clear();
                        bot->StopMoving();
                        return sScriptMgr->OnAreaTrigger(bot, pad);
                    }
        }
    }

    float x, y, z;
    if (bot->GetMotionMaster()->GetDestination(x, y, z) && destination.GetExactDist(x, y, z) < 1.0f)
        return true;

    if (bot->IsNonMeleeSpellCast(false))
        ai->InterruptSpell();
    bot->GetMotionMaster()->Clear();
    if (flying)
        bot->AddUnitMovementFlag(MOVEMENTFLAG_FLYING);
    bot->GetMotionMaster()->MovePoint(0, destination, false);
    return true;
}
}
