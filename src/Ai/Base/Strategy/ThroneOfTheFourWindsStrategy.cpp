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
#include "SpellAuras.h"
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

Tactic InFlight(Player* bot, Player* leader, Creature* boss)
{
    // Keep the raid at the leader's altitude, with separation for Lightning
    // Rod. A cloud fills its entire altitude band regardless of horizontal range.
    bool rod = bot->HasAura(LightningRod) || bot->HasAura(LightningRodActive);
    float height = leader->HasAura(EyeOfTheStorm) ? leader->GetPositionZ() : bot->GetPositionZ();
    float angle = boss->GetAngle(leader) + (rod ? 1.5f : 0.0f);
    std::vector<Creature*> clouds;
    bot->GetCreatureListWithEntryInGrid(clouds, 48190, 200.0f);
    for (Creature* cloud : clouds)
        if (std::abs(cloud->GetPositionZ() - height) <= 12.0f)
            height = cloud->GetPositionZ() - 18.0f;

    Position point(boss->GetPositionX() + 40.0f * std::cos(angle), boss->GetPositionY() + 40.0f * std::sin(angle),
        std::clamp(height, 190.0f, 335.0f));
    if (bot->GetExactDist(point) > 7.0f)
        return { Response::RideWind, point, {}, 0, true };

    return IsHealer(bot) ? Tactic::Hold() : Tactic::Focus(boss);
}

Tactic FinalPlatform(Player* bot, Player* leader, InstanceScript* raid)
{
    Creature* boss = raid->GetCreature(Alakir);
    if (!boss || !boss->IsAlive())
        return {};

    if (raid->GetBossState(Alakir) != IN_PROGRESS)
    {
        // Only board once the player takes a slipstream or reaches the center.
        if (leader->GetExactDist2d(boss) > 75.0f && !leader->HasAura(87740) &&
            (!leader->GetVehicleBase() || leader->GetVehicleBase()->GetEntry() != Slipstream))
            return Tactic::Hold();
        if (bot->GetExactDist2d(boss) <= 75.0f)
            return Tactic::Hold();
        if (Creature* wind = bot->FindNearestCreature(Slipstream, 85.0f))
        {
            if (bot->GetNPCIfCanInteractWith(wind->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
                return Tactic::SpellClick(wind);
            // A bot can finish the Conclave near the rim, out of click range.
            if (bot->GetExactDist2d(wind) > 5.0f)
                return Tactic::Move({ wind->GetPositionX(), wind->GetPositionY(), 199.57f });
        }
        return Tactic::Hold();
    }

    if (bot->HasAura(EyeOfTheStorm))
        return InFlight(bot, leader, boss);

    if (bot->GetExactDist2d(boss) > 75.0f)
        return Tactic::Hold();

    if (EncounterAura(boss, 88290) && !IsHealer(bot) && !(bot->GetGroup()->GetMemberFlags(bot->GetGUID()) & MEMBER_FLAG_MAINTANK))
        if (Creature* add = FindEnemy(bot, 47175, 60.0f))
            return Tactic::Focus(add);

    if (bot->GetExactDist2d(boss) > 41.0f)
    {
        float angle = boss->GetAngle(bot);
        return Tactic::Move({ boss->GetPositionX() + 37.0f * std::cos(angle), boss->GetPositionY() + 37.0f * std::sin(angle),
            boss->GetHomePosition().GetPositionZ() });
    }

    return IsHealer(bot) ? Tactic::Hold() : Tactic::Focus(boss);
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

    return FinalPlatform(bot, leader, raid);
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
        if (current == Outside || (bot->HasAura(JetStream) && destination.GetExactDist2d(Platforms[current]) > 60.0f))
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
