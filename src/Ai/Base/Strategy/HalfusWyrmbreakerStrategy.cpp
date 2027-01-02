/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "AllSpellScript.h"
#include "Creature.h"
#include "GameObject.h"
#include "GameObjectAI.h"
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
#include "SpellHistory.h"
#include "ThreatManager.h"
#include "WorldSession.h"
#include <algorithm>
#include <array>
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
using namespace std::chrono_literals;

enum Encounter : uint32
{
    Halfus          = 0,
    ProtoBehemoth   = 5,
    ActiveDragons   = 23,
    WhelpCage       = 28,
    Whelps          = 0x10,
    EmeraldWhelp    = 44641,
    Malevolent      = 83908,
    ShadowNova      = 83703,
    FuriousRoar     = 83710,
    ScorchingBreath = 83707
};

Position const Center = { -317.0f, -690.0f, 888.2f };
Position const WhelpLanding = { -337.0f, -705.0f, 888.2f };

struct Dragon
{
    uint32 flag;
    uint32 data;
    uint32 release;
    Position standby;
};

// Keep the same runner for a slot as other dragons become hostile.
// Standby locations leave a clear lane past Halfus before the pull.
Dragon const Dragons[] =
{
    { 0x04, 26, 83591, { -322.0f, -717.0f, 888.2f } }, // Storm Rider
    { 0x01, 25, 83589, { -287.0f, -663.0f, 888.2f } }, // Nether Scion
    { 0x08, 27, 83447, { -348.0f, -699.0f, 888.2f } }, // Time Warden
    { 0x02, 24, 83590, { -287.0f, -674.0f, 888.2f } }  // Slate Dragon
};

bool Releasing(Player* player)
{
    uint32 cast = Casting(player);
    return std::ranges::any_of(Dragons, [cast](Dragon const& dragon) { return dragon.release == cast; });
}

uint8 Wounds(Player* player)
{
    Aura* strikes = EncounterAura(player, Malevolent);
    return strikes ? strikes->GetStackAmount() : 0;
}

struct Raid
{
    std::vector<Player*> tanks;
    std::vector<Player*> runners;
    std::vector<Player*> healers;
    std::vector<Player*> alive;
    unsigned slot = 0;
    unsigned peers = 0;

    Raid(Player* bot, Creature* boss)
    {
        bool tank = IsTank(bot);
        bool ranged = !tank && (IsHealer(bot) || PlayerbotAI::IsRanged(bot, true));
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(member.guid);
            if (!player || !player->IsAlive() || player->GetExactDist2d(Center) > 100.0f || player->IsBeingTeleported())
                continue;

            alive.push_back(player);
            if (member.roles & lfg::PLAYER_ROLE_TANK)
            {
                tanks.push_back(player);
                if (member.flags & MEMBER_FLAG_MAINTANK)
                    std::swap(tanks.front(), tanks.back());
                continue;
            }
            if (!player->GetSession()->IsBot())
                continue;

            bool healer = member.roles & lfg::PLAYER_ROLE_HEALER;
            if (healer)
                healers.push_back(player);
            else if (member.roles & lfg::PLAYER_ROLE_DAMAGE)
                runners.push_back(player);

            if (!tank && ranged == (healer || PlayerbotAI::IsRanged(player, true)))
            {
                if (player == bot)
                    slot = peers;
                ++peers;
            }
        }

        if (runners.size() < 3)
            runners.insert(runners.end(), healers.begin(), healers.end());

        // Keep the assigned main tank through incidental threat on the pull.
        // Once Malevolent Strikes starts, follow actual swaps, including player taunts.
        auto current = std::ranges::find(tanks, boss->GetVictim());
        if (current != tanks.end() && (Wounds(tanks.front()) || Wounds(*current)))
            std::iter_swap(tanks.begin(), current);
        if (tanks.size() > 1 && Wounds(tanks[0]) >= (tanks.size() > 2 ? 5 : 6))
            for (size_t i = 1; i < tanks.size(); ++i)
                if (!Wounds(tanks[i]))
                {
                    // A player taking over must taunt before the bot lets go.
                    if (tanks[i]->GetSession()->IsBot())
                        std::swap(tanks[0], tanks[i]);
                    break;
                }
    }

    bool Runner(Player* bot, unsigned job) const
    {
        return !runners.empty() && runners[job % runners.size()] == bot;
    }
};

Tactic Release(Player* bot, Raid const& raid, InstanceScript* instance, uint32 active, bool staging)
{
    unsigned job = 0;
    if (active & Whelps)
    {
        if (raid.Runner(bot, job))
            if (GameObject* cage = instance->GetGameObject(WhelpCage))
            {
                // The door shares its origin with the solid cage. Approach the exposed side.
                Position const door = { -341.0f, -713.0f, 888.2f };
                if (staging)
                    return PositionAt(bot, door);
                if (!cage->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_NOT_SELECTABLE))
                {
                    if (bot->GetGameObjectIfCanInteractWith(cage->GetGUID()))
                        return Tactic::UseObject(cage);
                    return TakeCover(bot, door, 0.6f);
                }
            }
        ++job;
    }

    // Count in-flight releases (including manual ones) against the two
    // adult limit. A death opens a slot for the last responsive dragon.
    struct Task { Creature* npc; Position standby; unsigned runner; };
    std::array<Task, std::size(Dragons)> waiting;
    unsigned opened = 0, count = 0;
    for (Dragon const& dragon : Dragons)
    {
        if (!(active & dragon.flag))
            continue;

        Creature* npc = instance->GetCreature(dragon.data);
        if (npc && npc->IsAlive())
        {
            bool claimed = !staging && (!npc->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) ||
                std::ranges::any_of(raid.alive, [&](Player* player) { return Casting(player) == dragon.release; }));
            if (claimed)
                ++opened;
            else
                waiting[count++] = { npc, dragon.standby, job };
        }
        ++job;
    }

    for (unsigned i = 0; i < count && opened + i < 2; ++i)
    {
        if (!raid.Runner(bot, waiting[i].runner))
            continue;
        if (staging)
            return PositionAt(bot, waiting[i].standby);
        Creature* npc = waiting[i].npc;
        if (bot->GetNPCIfCanInteractWith(npc->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
            return Tactic::SpellClick(npc);
        return TakeCover(bot, npc->GetPosition(), 1.0f);
    }
    return {};
}

struct Pack
{
    std::vector<Creature*> adds;
    bool collecting = false;
    bool pending = false;
    bool secure = true;

    Pack(Player* bot, InstanceScript* instance, uint32 active)
    {
        if (active & Whelps)
        {
            std::vector<Creature*> whelps;
            bot->GetCreatureListWithEntryInGrid(whelps, EmeraldWhelp, 140.0f);
            std::ranges::sort(whelps, {}, [](Creature* whelp) { return whelp->GetGUID(); });
            for (Creature* whelp : whelps)
                Inspect(bot, whelp);
        }
        for (Dragon const& dragon : Dragons)
            if (active & dragon.flag)
                if (Creature* npc = instance->GetCreature(dragon.data))
                    Inspect(bot, npc);
    }

    void Inspect(Player* bot, Creature* npc)
    {
        if (!npc->IsAlive())
            return;
        if (!npc->HasReactState(REACT_AGGRESSIVE) || !bot->IsValidAttackTarget(npc))
        {
            collecting |= npc->GetEntry() == EmeraldWhelp;
            pending = true;
            if (!npc->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK))
                secure = false;
            return;
        }

        adds.push_back(npc);
        Unit* victim = npc->GetVictim();
        if (!victim || !victim->IsPlayer() || !IsTank(victim->ToPlayer()))
            secure = false;
    }
};

Position Offset(Position const& origin, float angle, float range)
{
    return { origin.GetPositionX() + std::cos(angle) * range, origin.GetPositionY() + std::sin(angle) * range,
        Center.GetPositionZ() };
}

Tactic MoveClear(Player* bot, Position const& spot, HalfusPull const& pull)
{
    // Check both the current and desired positions. A second missile
    // can land before it is safe to return to our normal spread.
    std::vector<Hazard> danger;
    for (auto const& missile : pull.fireballs)
        danger.push_back({ missile.destination, 5.8f });

    if (!danger.empty())
    {
        if (Tactic escape = Avoid(bot, danger, &Center, 50.0f, 3.0f); escape.response == Response::Move)
            return escape;
        if (!ClearApproach(*bot, spot, danger))
            return {};
    }

    return PositionAt(bot, spot, 2.2f);
}

Tactic Tank(PlayerbotAI* ai, Raid const& raid, Pack const& pack, Creature* boss, HalfusPull const& pull, bool roar)
{
    Player* bot = ai->GetBot();
    bool main = raid.tanks.front() == bot;
    Creature* target = main ? boss : nullptr;
    Creature* loose = main && boss->GetVictim() != bot ? boss : nullptr;
    // Leave room on the threat table for the boss tank, even when
    // attacking the pack with cleaves that would also hit Halfus.
    auto const& threat = boss->GetThreatManager();
    bool highThreat = !main && threat.GetThreat(bot) >= 0.8f * threat.GetThreat(raid.tanks.front());
    bool canCleave = !highThreat || !bot->IsWithinDistInMap(boss, 10.0f);
    unsigned nearby = 0;
    unsigned looseWhelps = 0;
    if (!main || raid.tanks.size() == 1)
    {
        unsigned index = 0;
        for (Creature* add : pack.adds)
        {
            nearby += bot->IsWithinDistInMap(add, 7.0f);
            looseWhelps += add->GetEntry() == EmeraldWhelp && add->GetVictim() != bot && bot->IsWithinDistInMap(add, 8.0f);
            if (!main && raid.tanks[1 + index++ % (raid.tanks.size() - 1)] != bot)
                continue;
            if (!target)
                target = add;
            if (add->GetVictim() != bot && (!loose || loose->GetEntry() == EmeraldWhelp))
                loose = add;
        }
    }
    // Meet the pack where it lands. Pick it up together before
    // dragging it back, preserving the single-target taunt for an adult.
    if (!main && raid.tanks[1] == bot && pack.collecting)
    {
        if (bot->getClass() == CLASS_WARRIOR && boss->GetVictim() == raid.tanks.front() && bot->GetPower(POWER_RAGE) < 200)
            if (Tactic rage = CastAvailable(ai, bot, { 6673, 469 }); rage.response == Response::Cast)
                return rage;
        return TakeCover(bot, WhelpLanding, 1.8f);
    }
    if (nearby >= 3 && !main && canCleave)
    {
        if (looseWhelps >= 3 && !bot->IsWithinDistInMap(boss, 12.0f))
            if (Tactic area = CastAvailable(ai, bot, { 1161, 5209 }); area.response == Response::Cast)
                return area;
        if (Tactic sweep = HandleSwarm(ai, nearby, nullptr); sweep.response == Response::Cast)
            return sweep;
    }
    if (loose && (loose->GetEntry() != EmeraldWhelp || pack.adds.size() < 3 || pull.started + 10s < GameTime::GetGameTimeSteadyPoint()))
    {
        if (Tactic taunt = CastAvailable(ai, loose, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;
        if (!main && !bot->IsWithinMeleeRange(loose))
            if (Tactic hit = CastAvailable(ai, loose, { 31935, 57755, 45477, 16857 }); hit.response == Response::Cast)
                return hit;
    }

    if (roar || bot->HealthBelowPct(60) || (!main && target && (pack.adds.size() > 1 || Wounds(bot))))
        if (Tactic defend = TankCooldown(ai, roar || Wounds(bot) || bot->HealthBelowPct(45)); defend.response == Response::Cast)
            return defend;

    // When a player tanks Halfus, bring the pack to their position.
    Position anchor = { -317.0f, -683.0f, Center.GetPositionZ() };
    if (!main && !raid.tanks.front()->GetSession()->IsBot())
        anchor = Offset(*boss, boss->GetOrientation(), 6.0f);
    if (Tactic move = MoveClear(bot, anchor, pull); move.response == Response::Move)
        return move;

    if (nearby == 2 && canCleave)
        if (Tactic cleave = HandleSwarm(ai, nearby, nullptr); cleave.response == Response::Cast)
            return cleave;
    if (!main && loose && bot->IsWithinMeleeRange(loose))
        target = loose;
    if (!target && (pack.pending || !pack.adds.empty() || highThreat || Wounds(bot)))
        return { Response::PauseDamage, {}, {} };
    return Tactic::Focus(target ? target : boss);
}

Tactic Heal(PlayerbotAI* ai, Raid const& raid, bool danger)
{
    Player* bot = ai->GetBot();
    Player* patient = nullptr;
    unsigned injured = 0;
    bool channel = false;
    for (Player* player : raid.alive)
    {
        channel |= Casting(player) == 740 || Casting(player) == 64843;
        if (!bot->IsWithinDistInMap(player, 39.0f) || !bot->IsWithinLOSInMap(player))
            continue;

        injured += player->HealthBelowPct(75);
        if (player->HealthBelowPct(danger ? 97 : 84) && (!patient || player->GetHealthPct() < patient->GetHealthPct()))
            patient = player;
    }

    if (!raid.tanks.empty() && (!patient || patient->HealthAbovePct(40)))
    {
        auto index = std::ranges::find(raid.healers, bot) - raid.healers.begin();
        Player* tank = raid.tanks[index % raid.tanks.size()];
        if (tank->HealthBelowPct(danger ? 96 : 85) && bot->IsWithinDistInMap(tank, 39.0f) && bot->IsWithinLOSInMap(tank))
            patient = tank;
    }

    if (!patient)
        return Tactic::Hold();
    if (injured >= 3 && patient->HealthAbovePct(38))
    {
        if (danger && !channel)
            if (Tactic cd = CastAvailable(ai, bot, { 740, 64843 }); cd.response == Response::Cast)
                return cd;
        if (Tactic group = CastAvailable(ai, patient, { 34861, 48438, 1064, 82327 }); group.response == Response::Cast)
            return group;
    }
    if (Tactic heal = HealFocusedTarget(ai, patient, danger); heal.response == Response::Cast)
        return heal;
    return Tactic::Hold();
}

bool Active(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    return bot->IsAlive() && bot->GetMapId() == 671 && !bot->GetMap()->IsHeroic() &&
        bot->GetGroup() && bot->GetGroup()->isRaidGroup() && bot->GetGroup()->GetLfgRoles(bot->GetGUID()) &&
        !bot->GetVehicle() && !ai->HasStrategy("stay", ai->GetState()) && bot->GetExactDist2d(Center) <= 100.0f;
}
}

HalfusPull& EncounterTrigger::GetHalfusPull(Creature* boss)
{
    if (_halfus.boss != boss->GetGUID() || _halfus.instance != boss->GetInstanceId())
    {
        _halfus = {};
        _halfus.boss = boss->GetGUID();
        _halfus.instance = boss->GetInstanceId();
        _halfus.started = GameTime::GetGameTimeSteadyPoint();
    }
    return _halfus;
}

bool OpenWhelpCage(Player* bot, GameObject* cage)
{
    // This door handles CMSG_GAMEOBJ_REPORT_USE, not GameObject::Use.
    return cage->GetEntry() == 205087 && !bot->IsCharming() && cage->AI()->OnReportUse(bot);
}

bool BlockHalfusAction(Action* action, Tactic const& tactic)
{
    if (tactic.response == Response::SpellClick || tactic.response == Response::UseObject)
        return true;
    auto* cast = dynamic_cast<CastSpellAction*>(action);
    if (!cast)
        return false;

    if (tactic.response == Response::Focus)
        if (Unit* target = cast->GetTarget(); target && target->IsCreature() && target->GetGUID() != tactic.target)
            return true;
    return false;
}

bool CheckHalfusInterrupt(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || instance->GetBossState(Halfus) != IN_PROGRESS || !Active(ai))
        return false;
    Creature* boss = instance->GetCreature(Halfus);
    if (!boss || Casting(boss) != ShadowNova || Releasing(bot))
        return false;

    // Nova can be queued directly after the third stun. The normal
    // player cast path checks whether the racial or Blink is usable.
    if (bot->HasUnitState(UNIT_STATE_STUNNED) && EncounterAura(bot, FuriousRoar))
    {
        bool interruptReady = false;
        for (uint32 id : { 6552, 1766, 47528, 96231, 57994, 2139, 34490, 80964, 80965 })
            if (bot->HasSpell(id) && !bot->GetSpellHistory()->HasCooldown(id))
            {
                interruptReady = true;
                break;
            }
        if (!interruptReady || !bot->IsWithinDistInMap(boss, 35.0f))
            return false;
        if (bot->HasSpell(59752) && !bot->GetSpellHistory()->HasCooldown(59752) &&
            bot->CastSpell(bot, 59752) == SPELL_CAST_OK)
        {
            if (bot->HasUnitState(UNIT_STATE_STUNNED))
                return true;
        }
        else if (bot->HasSpell(1953) && !bot->GetSpellHistory()->HasCooldown(2139) &&
            !bot->GetSpellHistory()->HasCooldown(1953) && Offset(*bot, bot->GetOrientation(), 20.0f).GetExactDist2d(Center) < 32.0f)
            return bot->CastSpell(bot, 1953) == SPELL_CAST_OK;
        else
            return false;
    }

    // Each ready interrupt gets a chance in update order. A successful
    // kick ends the cast, leaving the others ready for the next Nova.
    Tactic kick = Interrupt(ai, boss);
    if (kick.response != Response::Cast)
        return false;
    if (bot->IsNonMeleeSpellCast(false, false, true))
        ai->InterruptSpell();
    if (!bot->HasInArc(float(M_PI), boss))
        bot->SetOrientation(bot->GetAngle(boss));
    return ai->CastSpell(kick.spellId, boss);
}

Tactic HandleHalfus(PlayerbotAI* ai)
{
    if (!Active(ai))
        return {};
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    Creature* boss = instance ? instance->GetCreature(Halfus) : nullptr;
    if (!boss || !boss->IsAlive())
        return {};

    uint32 active = instance->GetData(ActiveDragons);
    bool staging = instance->GetBossState(Halfus) != IN_PROGRESS;
    if (staging)
    {
        Player* leader = ai->GetMaster();
        if (!leader || !leader->IsAlive() || leader->IsInCombat() || !leader->IsInMap(bot) ||
            !leader->IsInDist2d(-320.0f, -665.0f, 18.0f) || leader->GetExactDist2d(boss) < 30.0f)
            return {};
    }

    if (Releasing(bot))
        return Tactic::Hold();
    Raid raid(bot, boss);
    if (staging && (active & Whelps) && raid.tanks.size() >= 2 && bot == raid.tanks[1])
        return PositionAt(bot, WhelpLanding);
    Tactic release = Release(bot, raid, instance, active, staging);
    if (staging || release.response != Response::None)
        return release;

    auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
    if (!trigger)
        return {};
    HalfusPull& pull = trigger->GetHalfusPull(boss);
    auto now = GameTime::GetGameTimeSteadyPoint();
    std::erase_if(pull.fireballs, [now](auto const& missile) { return missile.impact < now; });
    bool roar = Casting(boss) == FuriousRoar || (pull.roars && (now < pull.lastRoar + 3s ||
        (pull.roars == 3 && now >= pull.lastRoar + 21s))) || (!pull.roars && boss->HealthBelowPct(52));

    if (roar && !IsTank(bot))
    {
        if (IsHealer(bot) && !bot->HasAura(642))
            if (Tactic shield = CastAvailable(ai, bot, { 642 }); shield.response == Response::Cast)
                return shield;
        if (!bot->HasAura(48792))
            if (Tactic immune = CastAvailable(ai, bot, { 48792 }); immune.response == Response::Cast)
                return immune;
    }

    Pack pack(bot, instance, active);
    if (IsTank(bot) && !raid.tanks.empty())
        return Tank(ai, raid, pack, boss, pull, roar);

    bool healer = IsHealer(bot);
    bool ranged = healer || PlayerbotAI::IsRanged(bot, true);
    Creature* target = pack.adds.empty() ? boss : pack.adds.front();
    Position spot;
    if (ranged)
    {
        spot = Offset(Center, 2.0f * float(M_PI) * raid.slot / std::max(1u, raid.peers), 20.0f);
        // A newly bound dragon may still be on the far side of the room.
        if (!healer && spot.GetExactDist2d(target) > 28.0f + target->GetCombatReach())
            spot = Offset(*target, target->GetAngle(&spot), 24.0f);
    }
    else
        spot = Offset(*target, float(M_PI) * (1.5f + 1.4f * ((raid.slot + 0.5f) / std::max(1u, raid.peers) - 0.5f)),
            std::clamp(target->GetCombatReach() * 0.65f, 2.5f, 7.0f));

    Tactic move = MoveClear(bot, spot, pull);
    if (move.interruptCast)
        return move;
    if (now > pull.started + 3s && (pack.secure || now > pull.started + 12s) && (!pack.adds.empty() || !pack.pending))
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;

    if (healer)
    {
        Creature* proto = instance->GetCreature(ProtoBehemoth);
        bool danger = roar || !pack.adds.empty() || (proto && Casting(proto) == ScorchingBreath);
        if (Tactic heal = Heal(ai, raid, danger); heal.response == Response::Cast)
            return heal;
        return move.response == Response::Move ? move : Tactic::Hold();
    }

    if (move.response == Response::Move)
        return move;
    if (pack.adds.empty() && pack.pending)
        return { Response::PauseDamage, {}, {}, 0, true };
    if (bot->GetVictim() == target)
    {
        if (Tactic burst = BurstDamage(ai, target); burst.response == Response::Cast)
            return burst;
        unsigned nearby = 0;
        for (Creature* add : pack.adds)
            nearby += bot->IsWithinDistInMap(add, 7.0f);
        if (Tactic aoe = HandleSwarm(ai, nearby, nullptr); aoe.response == Response::Cast)
            return aoe;
        if (pack.adds.size() >= 3)
            if (Tactic shot = CastAvailable(ai, target, { 2643, 44457 }); shot.response == Response::Cast)
                return shot;
    }
    return Tactic::Focus(target);
}
}

// Track the actual cast destinations and durations. The Proto-Behemoth
// can have several slow Fireballs in flight at the same time.
class HalfusBotSpells : public AllSpellScript
{
public:
    HalfusBotSpells() : AllSpellScript("playerbots_halfus") { }

    void OnSpellCast(Spell* spell, WorldObject* caster, SpellInfo const* info, bool /*skipCheck*/) override
    {
        bool roar = (info->Id == 83710 || info->Id == 86169) && caster->GetEntry() == 44600;
        if (!roar && ((info->Id != 83720 && info->Id != 83733) || caster->GetEntry() != 44687 || !spell->m_targets.HasDst()))
            return;
        if (caster->GetMapId() != 671 || caster->GetMap()->IsHeroic())
            return;
        InstanceScript* instance = caster->GetInstanceScript();
        if (!instance || instance->GetBossState(0) != IN_PROGRESS)
            return;
        Creature* boss = instance->GetCreature(0);
        if (!boss)
            return;

        auto now = GameTime::GetGameTimeSteadyPoint();
        std::vector<Player*> players;
        caster->GetPlayerListInGrid(players, 160.0f);
        for (Player* player : players)
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(player))
                if (auto* trigger = dynamic_cast<CataclysmDungeons::EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter")))
                {
                    auto& pull = trigger->GetHalfusPull(boss);
                    if (roar)
                    {
                        if (pull.roars == 3 || now > pull.lastRoar + std::chrono::seconds(6))
                            pull.roars = 0;
                        ++pull.roars;
                        pull.lastRoar = now;
                    }
                    else
                    {
                        std::erase_if(pull.fireballs, [now](auto const& missile) { return missile.impact < now; });
                        pull.fireballs.push_back({ *spell->m_targets.GetDstPos(), now + Milliseconds(spell->GetDelayMoment() + 150) });
                    }
                }
    }
};

void AddHalfusBotScripts()
{
    new HalfusBotSpells();
}
