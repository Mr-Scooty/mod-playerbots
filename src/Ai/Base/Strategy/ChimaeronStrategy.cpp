/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "Creature.h"
#include "GameTime.h"
#include "GenericSpellActions.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "WorldSession.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <vector>

namespace CataclysmDungeons
{
namespace
{
enum Encounter : uint32
{
    Chimaeron        = 2,
    Mixture          = 82705,
    DivineGuardian   = 70940,
    Massacre         = 82848,
    Break            = 82881,
    DoubleAttack     = 88826,
    Feud             = 88872,
    Mortality        = 82934,
    MortalityRaid    = 82890,
    HealingRain      = 73920,
    DivineHymn       = 64843,
    Tranquility      = 740,
    RallyingCry      = 97462,
    PowerWordBarrier = 62618,
    SpiritLinkTotem  = 98008
};

constexpr uint32 SafeHealth = 10001;
constexpr std::initializer_list<uint32> FastHeals = { 2061, 8004, 8936, 19750 };
constexpr float Pi = float(M_PI);

struct Member
{
    Player* player;
    uint8 party;
};

struct Raid
{
    Player* main = nullptr;
    Player* off = nullptr;
    std::vector<Member> alive;
    std::vector<ObjectGuid> incoming;
    uint32 slot = 0;
    uint32 healer = 0;
    uint32 healerCount = 0;
    uint32 critical = 0;
    uint32 injured = 0;
    bool channeling = false;
    bool protectedRaid = false;
    bool rally = false;
    bool guardian = false;

    Raid(Player* bot, Creature* boss)
    {
        // Leave holes for dead players to keep everyone else's spread
        // position stable. Reserve the two front slots for the tanks.
        alive.reserve(bot->GetGroup()->GetMembersCount());
        uint32 near = 2, far = 24;
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(member.guid);
            if (!player || player->GetExactDist2d(boss) > 80.0f)
                continue;

            bool tank = member.roles & lfg::PLAYER_ROLE_TANK;
            if (!tank)
            {
                uint32 index = (member.roles & lfg::PLAYER_ROLE_DAMAGE) && !PlayerbotAI::IsRanged(player, true) ? near++ : far--;
                if (player == bot)
                    slot = index;
            }
            if (!player->IsAlive())
                continue;

            if (tank)
            {
                if (!main || (member.flags & MEMBER_FLAG_MAINTANK))
                {
                    off = main;
                    main = player;
                }
                else if (!off)
                    off = player;
            }

            if (member.roles & lfg::PLAYER_ROLE_HEALER)
            {
                if (player == bot)
                    healer = healerCount;
                if (player->GetSession()->IsBot())
                    ++healerCount;
                uint32 cast = Casting(player);
                channeling |= cast == Tranquility || cast == DivineHymn;
                if (std::find(FastHeals.begin(), FastHeals.end(), cast) != FastHeals.end())
                    if (Spell* spell = player->GetCurrentSpell(CURRENT_GENERIC_SPELL))
                        incoming.push_back(spell->m_targets.GetUnitTargetGUID());
            }

            alive.push_back({ player, member.group });
            critical += player->GetHealth() < SafeHealth;
            injured += player->HealthBelowPct(80);
            guardian |= player->HasAura(DivineGuardian);
            rally |= player->HasAura(97463);
            protectedRaid |= player->HasAura(81782) || player->HasAura(98007);
        }

        if (bot == off)
            slot = 1;
    }

    unsigned IncomingHeals(Player* target) const
    {
        return std::count(incoming.begin(), incoming.end(), target->GetGUID());
    }
};

// Chimaeron has 20 yards of combat reach. Both rings remain within
// melee range, with over seven yards between adjacent slime targets.
Position Formation(Creature* boss, Raid const& raid, bool stacked, bool waking = false)
{
    Position const& home = boss->GetHomePosition();
    float angle = home.GetOrientation();
    float radius = 10.8f;
    if (stacked)
    {
        angle += Pi;
        radius = 8.0f;
    }
    else if (raid.slot < 2)
    {
        // Chimaeron wakes on the nearest player.
        if (!raid.slot)
            radius = 9.7f;
        angle += (raid.slot ? 1.0f : -1.0f) * Pi / 9.0f;
    }
    else if (raid.slot < 9)
        angle += Pi + (raid.slot % 2 ? 1 : -1) * float((raid.slot - 1) / 2) * (2.0f * Pi / 9.0f);
    else
    {
        // Distribute smaller rosters around the outer circle as well.
        uint32 index = 24 - raid.slot;
        // At the larger pull radius, skirt the cage behind the boss.
        angle += Pi + (waking ? Pi / 32.0f : Pi / 16.0f) + (index % 8) * Pi / 4.0f + (index / 8) * Pi / 8.0f;
        radius = 18.8f;
    }

    // Inside Chimaeron's combat reach the nearest-player search sees
    // every candidate at distance zero. Leave only the main tank there
    // until he wakes, then step inward before the first slime volley.
    if (waking && raid.slot != 0)
    {
        radius = boss->GetCombatReach() + 3.0f;
        if (raid.slot == 2)
            angle += Pi / 6.0f; // Keep the rear melee slot off the raised platform.
    }

    return { boss->GetPositionX() + radius * std::cos(angle), boss->GetPositionY() + radius * std::sin(angle),
        boss->GetPositionZ() };
}

// Hold damage before 20% until a Massacre lands and the raid can
// recover. Use the next Massacre if this one knocked the robot out.
// Both waits are bounded in case the raid has lost its healers.
struct Transition
{
    bool hold = false;
    bool recover = false;

    Transition(PlayerbotAI* ai, Creature* boss, Raid const& raid, bool feud, bool mortality)
    {
        auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
        if (!trigger)
            return;

        ChimaeronTransition& plan = trigger->GetChimaeronTransition();
        if (mortality || !boss->HealthBelowPct(24))
        {
            plan = {};
            return;
        }

        auto const now = GameTime::GetGameTimeSteadyPoint();
        if (plan.boss != boss->GetGUID())
        {
            plan = {};
            plan.boss = boss->GetGUID();
            plan.deadline = now + std::chrono::seconds(65);
        }

        if (plan.burn)
            return;

        bool casting = Casting(boss) == Massacre;
        if (feud || casting)
            plan.recovery = {};
        else if (plan.massacre || (plan.recovery == std::chrono::steady_clock::time_point{} &&
            raid.critical * 2 >= raid.alive.size()))
            plan.recovery = now;
        plan.massacre = casting;

        recover = plan.recovery != std::chrono::steady_clock::time_point{};
        if (recover && ((!raid.injured && now >= plan.recovery + std::chrono::seconds(2)) ||
            now >= plan.recovery + std::chrono::seconds(9)))
            plan.burn = true;
        if (now >= plan.deadline)
            plan.burn = true;
        hold = !plan.burn;
    }
};

Tactic RaidCooldown(PlayerbotAI* ai, Raid const& raid, Aura* feud)
{
    Player* bot = ai->GetBot();
    // Massacre leaves everyone at one. A single healing channel covers
    // the initial recovery. Save mitigation for the incoming slime.
    int32 remaining = feud->GetDuration();
    auto ground = [&](uint32 id)
    {
        return ai->CanCastSpell(id, bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
    };

    if (!raid.protectedRaid && remaining <= 17500 && remaining > 9500)
    {
        if (ground(PowerWordBarrier))
            return { Response::Cast, bot->GetPosition(), {}, PowerWordBarrier };

        if (remaining <= 15400)
        {
            if (!raid.guardian)
                if (Tactic guard = CastAvailable(ai, bot, { DivineGuardian }); guard.response == Response::Cast)
                    return guard;
            if (Tactic link = CastAvailable(ai, bot, { SpiritLinkTotem }); link.response == Response::Cast)
                return link;
        }
    }

    if (!raid.rally && remaining <= 16000 && remaining > 9500)
        if (Tactic rally = CastAvailable(ai, bot, { RallyingCry }); rally.response == Response::Cast)
            return rally;

    if (remaining <= 16000 && remaining > 9500 && bot->HealthBelowPct(65))
        if (Tactic defend = CastAvailable(ai, bot, { 48707, 498, 22812, 47585, 11426 }); defend.response == Response::Cast)
            return defend;

    if (!IsHealer(bot) || raid.injured < 3)
        return {};
    if (!raid.channeling && remaining > 20000)
        if (Tactic channel = CastAvailable(ai, bot, { Tranquility, DivineHymn }); channel.response == Response::Cast)
            return channel;

    if (ground(HealingRain))
        return { Response::Cast, bot->GetPosition(), {}, HealingRain };
    return {};
}

Tactic DamageSpell(PlayerbotAI* ai, Creature* boss)
{
    return CastAvailable(ai, boss, { 14914, 585, 403, 5176, 20271, 879 });
}

Tactic FastHeal(PlayerbotAI* ai, Player* player)
{
    return CastAvailable(ai, player, FastHeals);
}

// Start the heal just before the swing. In a 25-player raid the
// next swing can land two seconds later, even at four stacks of Break.
Tactic CoverTanks(PlayerbotAI* ai, Raid const& raid, Creature* boss, bool twice)
{
    Player* bot = ai->GetBot();
    Spell* spell = boss->GetCurrentSpell(CURRENT_GENERIC_SPELL);
    bool massacre = spell && Casting(boss) == Massacre;
    if (massacre)
    {
        // Time the heal to land *after* Massacre. A second healer
        // covers the short swing timer in 25-player raids.
        if (spell->GetRemainingCastTime() <= 850)
        {
            // Count casts actually in flight so another healer takes
            // over if the assigned one is moving or out of mana.
            if (raid.main && raid.IncomingHeals(raid.main) < (raid.healerCount >= 5 ? 2u : 1u))
                return FastHeal(ai, raid.main);
            if (raid.off && !raid.IncomingHeals(raid.off))
                return FastHeal(ai, raid.off);
        }
        if (!raid.critical || (raid.healer == 0 && raid.main && raid.main->GetHealth() >= SafeHealth))
            return Tactic::Hold();
    }

    if (raid.main && !twice && raid.main->GetHealth() < SafeHealth && !raid.IncomingHeals(raid.main))
        if (Tactic heal = FastHeal(ai, raid.main); heal.response == Response::Cast)
            return heal;

    if (raid.main && !twice && raid.healer == 0)
    {
        uint32 swing = boss->getAttackTimer(BASE_ATTACK);
        if (!massacre && swing <= 1100 && raid.main->HealthBelowPct(75) && !raid.IncomingHeals(raid.main))
            if (Tactic heal = FastHeal(ai, raid.main); heal.response == Response::Cast)
                return heal;

        // Keep this healer free while Break is up on the fast swing timer.
        if (!massacre && swing <= 2200 && raid.main->HasAura(Break) && raid.main->HasAura(Mixture))
            return Tactic::Hold();
    }

    if (raid.off && twice && raid.off->HealthBelowPct(70))
    {
        if (!raid.off->HasAura(33206) && !raid.off->HasAura(47788))
            if (Tactic save = CastAvailable(ai, raid.off, { 633, 33206, 47788 }); save.response == Response::Cast)
                return save;

        if (boss->getAttackTimer(BASE_ATTACK) <= 1400 && !raid.off->HasAura(6788) && !raid.off->HasAura(17))
            if (Tactic shield = CastAvailable(ai, raid.off, { 17 }); shield.response == Response::Cast)
                return shield;
        return FastHeal(ai, raid.off);
    }

    if (raid.off && raid.healer == 1 && raid.off->HealthBelowPct(90) &&
        (raid.healerCount > 3 || raid.critical < 2 || raid.off->GetHealth() < SafeHealth))
    {
        if (raid.off->GetHealth() < SafeHealth || twice)
            return FastHeal(ai, raid.off);
        return CastAvailable(ai, raid.off, { 2060, 82326, 77472, 5185 });
    }

    return {};
}

Tactic HealRaid(PlayerbotAI* ai, Raid const& raid, Creature* boss, bool heavy, bool doubleAttack)
{
    Player* bot = ai->GetBot();
    std::array<unsigned, MAX_RAID_SUBGROUPS> wounds = {};
    std::array<unsigned, MAX_RAID_SUBGROUPS> severity = {};
    std::vector<Member> patients;
    patients.reserve(raid.alive.size());
    for (Member const& ally : raid.alive)
    {
        Player* player = ally.player;
        if (!bot->IsWithinDistInMap(player, 39.0f) || !bot->IsWithinLOSInMap(player))
            continue;

        // The soaker has to survive the first physical hit with enough
        // health left for the Mixture to absorb the second one.
        bool soaker = player == raid.off && (doubleAttack || raid.healerCount <= 1 || raid.healer == 1);
        bool full = heavy || soaker || !player->HasAura(Mixture);
        if (player->GetHealth() < SafeHealth || (full && player->HealthBelowPct(95)))
        {
            // One fast heal will put a slime victim above the threshold.
            if (!heavy && player != raid.main && player != raid.off && raid.IncomingHeals(player))
                continue;

            patients.push_back(ally);
            if (player->HealthBelowPct(70))
            {
                ++wounds[ally.party];
                severity[ally.party] += 100 - uint32(player->GetHealthPct());
                if (player->GetHealth() < SafeHealth)
                    severity[ally.party] += 100;
            }
        }
    }

    if (!heavy && !doubleAttack && !raid.critical && boss->HealthAbovePct(25) &&
        bot->GetPower(POWER_MANA) < bot->GetMaxPower(POWER_MANA) * 0.65f)
    {
        if (Tactic mana = CastAvailable(ai, bot, { 29166, 16190 }); mana.response == Response::Cast)
            return mana;
        if (Tactic fiend = CastAvailable(ai, boss, { 34433 }); fiend.response == Response::Cast)
            return fiend;
    }

    if (patients.empty())
        return {};

    // Split healers across different endangered players after Massacre.
    // The first healer covers the next melee hit before starting an AoE.
    auto priority = [&](Player* player)
    {
        if (player == raid.off && doubleAttack)
            return 0;
        if (player->GetHealth() < SafeHealth)
        {
            if (player == raid.main)
                return 1;
            if (player == raid.off)
                return 2;
            return 3;
        }
        return player == raid.off ? 4 : 5;
    };
    std::stable_sort(patients.begin(), patients.end(), [&](Member const& a, Member const& b)
    {
        int lhs = priority(a.player), rhs = priority(b.player);
        return lhs != rhs ? lhs < rhs : a.player->GetHealthPct() < b.player->GetHealthPct();
    });

    // Reserve a tank healer. The other healers start with the
    // lowest-health exposed players, even if the tanks are safe.
    unsigned offset = raid.healer;
    if (!heavy && raid.healer && !doubleAttack && raid.main && raid.main->GetHealth() >= SafeHealth)
        --offset;
    Player* target = patients[offset % patients.size()].player;
    bool tank = target == raid.main || target == raid.off;
    if (patients.size() >= 3 && (heavy || (!tank && raid.critical > 5)))
    {
        if (Tactic instant = CastAvailable(ai, target, { 34861, 48438 }); instant.response == Response::Cast)
            return instant;

        // Prayer of Healing only covers one party. Prefer the party
        // with the largest deficit and avoid duplicating a pending cast.
        if (bot->HasSpell(596))
        {
            for (Member const& ally : raid.alive)
            {
                Spell* cast = ally.player->GetCurrentSpell(CURRENT_GENERIC_SPELL);
                if (!cast || cast->GetSpellInfo()->Id != 596)
                    continue;

                for (Member const& patient : patients)
                    if (patient.player->GetGUID() == cast->m_targets.GetUnitTargetGUID())
                    {
                        severity[patient.party] /= 2;
                        break;
                    }
            }

            Player* center = nullptr;
            unsigned worst = 0;
            for (Member const& ally : patients)
                if (wounds[ally.party] >= 3 && severity[ally.party] > worst)
                {
                    center = ally.player;
                    worst = severity[ally.party];
                }
            if (center)
                if (Tactic prayer = CastAvailable(ai, center, { 596 }); prayer.response == Response::Cast)
                    return prayer;
        }
        if (heavy)
            if (Tactic area = CastAvailable(ai, target, { 1064, 82327 }); area.response == Response::Cast)
                return area;
    }

    if (target->GetHealth() < SafeHealth || (tank && doubleAttack))
        if (Tactic fast = CastAvailable(ai, target, { 20473, 18562, 2061, 8004, 8936, 19750, 61295, 47540 });
            fast.response == Response::Cast)
            return fast;

    return CastAvailable(ai, target, { 47540, 20473, 61295, 18562, 2060, 82326, 77472, 5185, 2050, 635, 331, 50464, 2061, 8004, 8936, 19750 });
}

Tactic MortalityBurn(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    Unit* victim = boss->GetVictim();
    if (victim == bot)
    {
        if (Tactic save = TankCooldown(ai, true); save.response == Response::Cast)
            return save;

        if (!IsTank(bot))
        {
            if (Tactic avoid = CastAvailable(ai, bot, { 5277, 19263, 45438, 642, 47585 }); avoid.response == Response::Cast)
                return avoid;

            // Give the other damage dealers more time before the next
            // threat target is selected. Stay inside the room.
            Position const& home = boss->GetHomePosition();
            float angle = home.GetAngle(bot) + Pi / 3;
            Position point = { home.GetPositionX() + 26.0f * std::cos(angle),
                home.GetPositionY() + 26.0f * std::sin(angle), home.GetPositionZ() };
            if (bot->GetExactDist2d(boss) < 24.0f)
                if (Tactic move = PositionAt(bot, point); move.response == Response::Move)
                    return move;
        }
    }

    if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
        return haste;

    if (IsHealer(bot))
    {
        // Mortality cuts healing by 99%. Absorbs and damage reduction
        // still buy a few more swings even for a non-tank.
        if (victim && victim->IsPlayer())
        {
            if (!victim->HasAura(6788) && !victim->HasAura(17))
                if (Tactic shield = CastAvailable(ai, victim, { 17 }); shield.response == Response::Cast)
                    return shield;
            if (!victim->HasAura(33206))
                if (Tactic protect = CastAvailable(ai, victim, { 33206 }); protect.response == Response::Cast)
                    return protect;
        }
        if (Tactic damage = DamageSpell(ai, boss); damage.response == Response::Cast)
            return damage;
    }

    if (Tactic burst = BurstDamage(ai, boss); burst.response == Response::Cast)
        return burst;
    return Tactic::Focus(boss);
}
}

bool BlockChimaeronAction(Player* bot, Action* action)
{
    // Percentage-based healing burns all of a healer's mana on targets
    // already protected by the robot. Keep raid cooldowns for Feud.
    if (auto* cast = dynamic_cast<CastSpellAction*>(action))
        return IsHealer(bot) || cast->getSpell() == "rallying cry";
    return false;
}

Tactic HandleChimaeron(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!instance || !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) ||
        ai->HasStrategy("stay", ai->GetState()))
        return {};

    Creature* boss = instance->GetCreature(Chimaeron);
    if (!boss || !boss->IsAlive() || bot->GetExactDist2d(boss) > 80.0f)
        return {};

    Raid raid(bot, boss);
    // Finkle's dialogue gives the raid time to spread before the
    // first volley. No attack or taunt is allowed during the wake-up.
    if (instance->GetBossState(Chimaeron) != IN_PROGRESS)
    {
        if (Tactic move = PositionAt(bot, Formation(boss, raid, false, true), 0.45f); move.response == Response::Move)
            return move;
        if (!bot->HasAura(8185) && !bot->HasAura(20043))
            if (Tactic resist = CastAvailable(ai, bot, { 8184 }); resist.response == Response::Cast)
                return resist;
        return Tactic::Hold();
    }

    Aura* feud = EncounterAura(boss, Feud);
    bool const stack = feud || Casting(boss) == Feud;
    bool const mortality = EncounterAura(boss, Mortality) || bot->HasAura(MortalityRaid);
    Transition transition(ai, boss, raid, stack, mortality);
    if (mortality)
        return MortalityBurn(ai, boss);

    // Taunt only while Double Attack is armed. Massacre can cancel it
    // without a swing. A human tank always keeps their assigned job.
    bool const twice = !stack && boss->HasAura(DoubleAttack) && Casting(boss) != Massacre;
    Player* active = twice && raid.off ? raid.off : raid.main;
    if (!stack && bot == active)
    {
        if (boss->GetVictim() != bot)
            if (Tactic taunt = CastAvailable(ai, boss, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
                return taunt;

        if (twice || bot->GetHealth() < SafeHealth || (!bot->HasAura(Mixture) && bot->HealthBelowPct(60)))
            if (Tactic save = TankCooldown(ai, twice && (bot->HasAura(Break) || bot->HealthBelowPct(80)));
                save.response == Response::Cast)
                return save;
    }

    Position spot = Formation(boss, raid, stack);
    if (stack)
    {
        if (Tactic move = TakeCover(bot, spot, 1.5f); move.response == Response::Move)
            return move;
        // The shaman may have placed a different water totem during
        // the pull. Cover the stack against the nature volleys.
        if (!bot->HasAura(8185) && !bot->HasAura(20043))
            if (Tactic resist = CastAvailable(ai, bot, { 8184 }); resist.response == Response::Cast)
                return resist;
        if (feud)
        {
            // Once the last volley has landed, only heal players who
            // still need protection from the incoming Massacre.
            if (IsHealer(bot) && feud->GetDuration() < 6000 && !raid.critical)
                return Tactic::Hold();
            if (Tactic support = RaidCooldown(ai, raid, feud); support.response == Response::Cast)
                return support;
        }
    }
    else if (Tactic move = PositionAt(bot, spot, 0.45f); move.response == Response::Move)
        return move;

    bool const push = transition.recover || (boss->HealthBelowPct(24) && !transition.hold);
    if (push)
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;

    if (IsHealer(bot))
    {
        if (!stack)
            if (Tactic cover = CoverTanks(ai, raid, boss, twice); cover.response != Response::None)
                return cover;

        if (Tactic heal = HealRaid(ai, raid, boss, stack || push, twice); heal.response == Response::Cast)
            return heal;
        return Tactic::Hold();
    }

    if (transition.hold)
        return { Response::PauseDamage, {}, {}, 0, true };

    return Tactic::Focus(boss);
}
}
