/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "AllSpellScript.h"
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
#include "SpellHistory.h"
#include "ThreatManager.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>

namespace CataclysmDungeons
{
namespace
{
enum Chogall : uint32
{
    Encounter       = 3,
    Adherent        = 43622,
    Blood           = 43707,
    Creation        = 44045,
    Blaze           = 43585,

    Worshipping     = 91317,
    Fury            = 82524,
    ChosBlast       = 82518,
    GallsBlast      = 82523,
    Flaming         = 81194,
    Shadows         = 81572,
    Depravity       = 81713,
    SpilledBlood    = 81757,
    Fester          = 82299,
    Consume         = 82630,
    Corrupted       = 95821,
    Beam            = 82411,
    Accelerated     = 81836,
    SicknessWarning = 82235,
    Absolute        = 82170
};

constexpr float Pi = float(M_PI);
Position const Center = { -1161.9f, -798.6f, 835.1f };
Position const TankSpot = { -1161.9f, -824.0f, 835.1f };
Position const Stairs = { -1161.9f, -845.0f, 835.1f };
Position const Pool = { -1161.9f, -777.0f, 835.1f };

Position Offset(Position const& from, float angle, float distance)
{
    return { from.GetPositionX() + std::cos(angle) * distance, from.GetPositionY() + std::sin(angle) * distance,
        Center.GetPositionZ() };
}

Creature* ActiveBoss(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || bot->GetMapId() != 671 || bot->GetMap()->IsHeroic() || instance->GetBossState(Encounter) != IN_PROGRESS ||
        !bot->IsAlive() || bot->GetVehicle() || !bot->GetGroup() || !bot->GetGroup()->isRaidGroup() ||
        !bot->GetGroup()->GetLfgRoles(bot->GetGUID()) || bot->GetExactDist2d(Center) > 90.0f ||
        ai->HasStrategy("stay", ai->GetState()))
        return nullptr;
    return instance->GetCreature(Encounter);
}

bool FinalPhase(Creature* boss)
{
    return boss->HealthBelowPct(25) || Casting(boss) == Consume || boss->HasAura(Corrupted);
}

int32 FuryRemaining(Player* tank)
{
    for (uint32 spell : { ChosBlast, GallsBlast })
        if (Aura* aura = EncounterAura(tank, spell))
            return aura->GetDuration();
    return 0;
}

struct Raid
{
    std::vector<Player*> players;
    Player* tank = nullptr;
    Player* second = nullptr;
    unsigned slot = 0;
    unsigned ranged = 0;
    unsigned healer = 0;
    bool covered = false;
    bool atRange;

    explicit Raid(Player* bot)
    {
        atRange = IsHealer(bot) || (!IsTank(bot) && PlayerbotAI::IsRanged(bot, true));
        unsigned healers = 0;
        for (auto const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(member.guid);
            if (!player || !player->IsAlive() || player->IsBeingTeleported() || player->GetExactDist2d(Center) > 90.0f)
                continue;
            players.push_back(player);
            covered |= player->HasAura(97463) || player->HasAura(70940) || player->HasAura(98007) ||
                player->HasAura(740) || player->HasAura(64843);

            if (member.roles & lfg::PLAYER_ROLE_TANK)
            {
                if (!tank || (member.flags & MEMBER_FLAG_MAINTANK))
                {
                    second = tank;
                    tank = player;
                }
                else if (!second)
                    second = player;
            }
            else if (player->GetSession()->IsBot())
            {
                if (bot == player)
                {
                    slot = ranged;
                    healer = healers;
                }
                if (IsHealer(player))
                    ++healers;
                if (IsHealer(player) || PlayerbotAI::IsRanged(player, true))
                    ++ranged;
            }
        }

        // The debuffs last longer than the interval between two Furies.
        // The player with the older pair takes over, even during the burn.
        if (second && FuryRemaining(tank) > FuryRemaining(second))
            std::swap(tank, second);
    }
};

struct Room
{
    Creature* add = nullptr;
    Creature* corpse = nullptr;
    std::vector<Creature*> blood;
    std::vector<Creature*> eyes;
    std::vector<Hazard> hazards;
    bool pullAway = false;
    bool finish = false;

    Room(Player* bot, Creature* boss, EncounterTrigger& trigger, bool final)
    {
        if (Position const* impact = trigger.PendingGroundImpact(boss->GetGUID()))
            hazards.push_back({ *impact, 9.5f });

        std::vector<Creature*> nearby;
        bot->GetCreatureListWithEntryInGrid(nearby, 0, 135.0f);
        for (Creature* creature : nearby)
        {
            switch (creature->GetEntry())
            {
                case Blaze:
                    if (creature->IsAlive())
                        hazards.push_back({ *creature, 6.5f });
                    break;
                case Adherent:
                    if (!creature->IsAlive())
                    {
                        // The pool starts ticking 5.1 seconds after death.
                        // Let the tank already over the corpse run straight
                        // back through it before the first pulse.
                        if (creature->HasAura(SpilledBlood) || !IsTank(bot) || bot->GetExactDist2d(creature) >= 11.5f)
                            hazards.push_back({ *creature, 11.5f });
                        if (!corpse || creature->GetExactDist2d(Pool) < corpse->GetExactDist2d(Pool))
                            corpse = creature;
                    }
                    else if (!final && bot->IsValidAttackTarget(creature))
                        add = creature;
                    break;
                case Blood:
                case Creation:
                    // Tentacles are passive even when beaming. Their
                    // non-selectable flag drops when they transform.
                    if (creature->IsAlive() && bot->IsValidAttackTarget(creature))
                        (creature->GetEntry() == Blood ? blood : eyes).push_back(creature);
                    break;
                default:
                    break;
            }
        }

        ChogallPull& pull = trigger.GetChogallPull();
        if (!add)
            pull = {};
        else
        {
            auto now = GameTime::GetGameTimeSteadyPoint();
            if (pull.adherent != add->GetGUID())
            {
                pull.adherent = add->GetGUID();
                pull.fester = now + Seconds(40);
            }
            // Give the tank time to move the corpse out of the stack.
            // Resume full damage if the Fester deadline is approaching.
            bool urgent = now + Seconds(7) >= pull.fester || Casting(boss) == Fester;
            pullAway = add->HealthBelowPct(24) || now + Seconds(13) >= pull.fester;
            finish = urgent || !pullAway || add->GetExactDist2d(boss) >= 28.0f;
        }
    }

    bool Safe(Position const& spot) const
    {
        return spot.GetExactDist2d(Center) <= 52.0f && std::ranges::none_of(hazards,
            [&](Hazard const& h) { return spot.GetExactDist2d(h.center) < h.radius; });
    }

    // First choose a safe destination. If the straight line crosses
    // a pool, route around its edge instead of holding on the far side.
    Position ClearSpot(Player* bot, Position const& spot) const
    {
        if (Safe(spot))
            return spot;
        float angle = spot.GetAngle(bot);
        for (float d = 3.0f; d <= 24.0f; d += 3.0f)
            for (unsigned i = 0; i < 16; ++i)
            {
                Position point = Offset(spot, angle + i * Pi / 8, d);
                if (Safe(point))
                    return point;
            }
        return *bot;
    }

    Tactic Approach(Player* bot, Position const& spot, float tolerance) const
    {
        Position goal = ClearSpot(bot, spot);
        if (bot->GetExactDist2d(goal) <= tolerance || ClearApproach(*bot, goal, hazards))
            return PositionAt(bot, goal, tolerance);

        float best = 1000.0f;
        Tactic turn = Tactic::Hold();
        for (float step : { 8.0f, 14.0f, 21.0f })
            for (unsigned i = 0; i < 24; ++i)
            {
                Position point = Offset(*bot, bot->GetAngle(&goal) + i * Pi / 12, step);
                if (!Safe(point) || !ClearApproach(*bot, point, hazards))
                    continue;
                float cost = point.GetExactDist2d(goal) + step * 0.5f;
                if (!ClearApproach(point, goal, hazards))
                    cost += 12.0f;
                if (cost >= best)
                    continue;
                if (Tactic move = PositionAt(bot, point, 1.0f); move.response == Response::Move)
                {
                    best = cost;
                    turn = move;
                }
            }
        return turn;
    }
};

// Instant interrupts can still be waiting for the next map update.
// Leave a pending target to its interrupter and cover another channel.
bool InterruptPending(Player* bot, Unit* target)
{
    for (auto const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* player = bot->GetMap()->GetPlayer(member.guid))
            if (Spell* spell = player->GetCurrentSpell(CURRENT_GENERIC_SPELL))
                if (spell->m_targets.GetUnitTargetGUID() == target->GetGUID() &&
                    spell->GetSpellInfo()->HasEffect(SPELL_EFFECT_INTERRUPT_CAST))
                    return true;
    return false;
}

Tactic InterruptCast(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    // Do not rely on the current DPS target. A converted player remains
    // in the raid and can be interrupted without attacking that player.
    for (auto const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* victim = bot->GetMap()->GetPlayer(member.guid))
            if (victim != bot && EncounterAura(victim, Worshipping) && !InterruptPending(bot, victim))
                if (Tactic kick = Interrupt(ai, victim); kick.response == Response::Cast)
                    return kick;

    // Leave nearby beams to melee if a ranged bot can stop one
    // farther out. Prefer the actual channel to a new wind-up.
    std::vector<Creature*> enemies;
    bot->GetCreatureListWithEntryInGrid(enemies, FinalPhase(boss) ? Creation : Adherent, 45.0f);
    std::erase_if(enemies, [](Creature* enemy)
    {
        uint32 spell = Casting(enemy);
        return !enemy->IsAlive() || (spell != Depravity && spell != Beam);
    });
    if (enemies.empty())
        return {};
    bool ranged = bot->HasSpell(2139) || bot->HasSpell(57994) || bot->HasSpell(34490);
    std::ranges::sort(enemies, {}, [bot, ranged](Creature* enemy)
    {
        float distance = bot->GetDistance(enemy);
        return (ranged ? -distance : distance) - (enemy->GetCurrentSpell(CURRENT_CHANNELED_SPELL) ? 50.0f : 0.0f);
    });
    for (Creature* enemy : enemies)
        if (Tactic kick = Interrupt(ai, enemy); kick.response == Response::Cast && !InterruptPending(bot, enemy))
            return kick;
    return {};
}

Tactic FaceAway(Player* bot, Raid const& raid)
{
    // Aim the five-yard cone through the widest opening. The last
    // second of the warning matters, not the persistent Sickness aura.
    float best = -1.0f, direction = bot->GetOrientation();
    for (unsigned i = 0; i < 24; ++i)
    {
        float angle = i * Pi / 12;
        float gap = Pi;
        for (Player* player : raid.players)
            if (player != bot && bot->GetExactDist2d(player) < 7.0f)
                gap = std::min(gap, std::abs(std::remainder(angle - bot->GetAngle(player), 2 * Pi)));
        if (gap > best)
        {
            best = gap;
            direction = angle;
        }
    }
    return { Response::TurnAway, { 0.0f, 0.0f, 0.0f, direction }, {}, 0, true };
}

Tactic Heal(PlayerbotAI* ai, Raid const& raid, Creature* boss, bool final)
{
    Player* bot = ai->GetBot();
    std::vector<Player*> dispels;
    Player* patient = nullptr;
    unsigned hurt = 0;
    float best = 100.0f;
    for (Player* player : raid.players)
    {
        if (player->HasAura(Absolute) || EncounterAura(player, Worshipping) ||
            !bot->IsWithinDistInMap(player, 39.0f) || !bot->IsWithinLOSInMap(player))
            continue;
        if (player->HasAura(Accelerated))
            dispels.push_back(player);
        hurt += player->HealthBelowPct(75);
        bool tank = player == boss->GetVictim() || (IsTank(player) && !player->getAttackers().empty());
        float score = player->GetHealthPct() - (tank ? 12.0f : 0.0f) - (EncounterAura(player, Beam) ? 8.0f : 0.0f);
        if (score < best && player->HealthBelowPct(final || tank ? 95 : 85))
        {
            best = score;
            patient = player;
        }
    }
    if (!dispels.empty())
        if (Tactic dispel = DispelAlly(ai, dispels[raid.healer % dispels.size()]); dispel.response == Response::Cast)
            return dispel;
    if (patient && patient->HealthBelowPct(40))
        return HealFocusedTarget(ai, patient, true);
    if (final && !raid.covered && hurt >= 3)
        if (Tactic save = CastAvailable(ai, bot, { 98008, 740, 64843 }); save.response == Response::Cast)
            return save;
    if (!patient)
        return {};
    if (hurt >= 3)
        if (Tactic group = CastAvailable(ai, patient, { 34861, 48438, 1064, 82327 }); group.response == Response::Cast)
            return group;
    return HealFocusedTarget(ai, patient, final || IsTank(patient) || EncounterAura(boss, Shadows));
}

Creature* Priority(std::vector<Creature*> const& pack, WorldObject* from)
{
    Creature* target = nullptr;
    for (Creature* add : pack)
        if (!target || add->GetExactDist2d(from) < target->GetExactDist2d(from))
            target = add;
    return target;
}

Tactic Cleave(PlayerbotAI* ai, Creature* target, Room const& room, bool ranged)
{
    Player* bot = ai->GetBot();
    bool blood = target->GetEntry() == Blood;
    auto const& pack = blood ? room.blood : room.eyes;
    if (blood)
    {
        if (Tactic slow = LaunchIceTrap(ai, target); slow.response == Response::Cast)
            return slow;
        if (bot->GetExactDist2d(target) < 8.0f)
            if (Tactic freeze = CastAvailable(ai, bot, { 122, 46968 }); freeze.response == Response::Cast)
                return freeze;
    }
    if (bot->GetVictim() != target)
        return Tactic::Focus(target);

    if (std::ranges::any_of(pack, [&](Creature* other) { return other != target && other->GetExactDist2d(target) < 10.0f; }))
    {
        if (!ranged && bot->IsWithinMeleeRange(target))
            return CastAvailable(ai, bot, { 51723, 1680, 53385, 48721, 779, 62078, 6343, 77758, 26573, 2812 });
        if (Tactic chain = CastAvailable(ai, target, { 2643, 48045, 421 }); chain.response == Response::Cast)
            return chain;
        if (Tactic area = CastAvailable(ai, target, { 10, 5740, 16914, 61882 }); area.response == Response::Cast)
            return { Response::Cast, target->GetPosition(), {}, area.spellId };
    }
    if (blood && !target->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED))
        return CastAvailable(ai, target, { 5116, 45524, 116 });
    return {};
}

Position TankPosition(Player* bot, Room const& room, Creature* boss, bool final, bool primary)
{
    if (primary)
    {
        // Bring the boss to the foot of the stairs for Consume. Creations
        // spawn around players. Pull onto nearby tentacles for melee cleave.
        if (final)
        {
            if (Creature* eye = Priority(room.eyes, boss))
                if (eye->GetExactDist2d(Stairs) < 26.0f)
                {
                    if (!boss->IsWithinMeleeRange(eye))
                        return Offset(*eye, boss->GetAngle(eye), 5.0f);
                    if (bot->IsWithinMeleeRange(boss))
                        return *bot;
                }
            return Stairs;
        }
        // Make the initial pull past the tank position, then cross
        // through Cho'gall so his back faces the raid.
        if (boss->GetPositionY() < TankSpot.GetPositionY() - 1.0f && bot->GetPositionY() > boss->GetPositionY())
            return Center;
        return TankSpot;
    }
    Creature* add = room.add;
    if (!add)
        return boss->GetDistance(bot) > 34.0f && !final ? Center : Offset(*boss, boss->GetAngle(&Pool), 5.0f);
    if (add->GetVictim() != bot && bot->GetDistance(add) > 24.0f)
        return Offset(*add, add->GetAngle(bot), 18.0f);

    if (room.pullAway)
    {
        if (room.corpse)
        {
            // The add stops short of its tank. Approach the old pool's
            // edge so the next wave will run down the same lane.
            return Offset(*room.corpse, room.corpse->GetAngle(&Pool), 13.0f);
        }
        return Offset(*boss, boss->GetAngle(&Pool), 35.0f);
    }
    return Offset(*boss, boss->GetAngle(&Pool), 5.0f);
}

Tactic Tank(PlayerbotAI* ai, Raid const& raid, Room const& room, Creature* boss, bool final)
{
    Player* bot = ai->GetBot();
    // Keep holding the boss until the incoming tank actually taunts.
    // A human may wait, or the other bot may be Worshipping.
    bool primary = bot == raid.tank || boss->GetVictim() == bot;
    Creature* target = primary || !room.add ? boss : room.add;
    bool standby = !primary && !room.add;
    if (bot->getClass() == CLASS_WARRIOR && !bot->HasAura(71))
        if (Tactic stance = CastAvailable(ai, bot, { 71 }); stance.response == Response::Cast)
            return stance;

    // Fester often overlaps a swap. Get back from the blood pool before
    // taunting off the other tank, so the boss stays away from the adds.
    bool returning = primary && raid.second && boss->GetVictim() == raid.second && bot->GetExactDist2d(boss) > 14.0f;
    if (!standby && !returning && target->HasReactState(REACT_AGGRESSIVE) && target->GetVictim() != bot && Casting(target) != Fury)
        if (Tactic taunt = CastAvailable(ai, target, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;

    if (target->GetVictim() == bot && (bot->HealthBelowPct(66) || Casting(target) == Fury || EncounterAura(target, Flaming)))
        if (Tactic cd = TankCooldown(ai, bot->HealthBelowPct(45)); cd.response == Response::Cast)
            return cd;

    if (!standby && target->HasReactState(REACT_AGGRESSIVE) && bot->GetVictim() != target && bot->IsWithinMeleeRange(target))
        return Tactic::Focus(target);

    if (standby && final && !room.eyes.empty())
        return {}; // Help kill Creations between swaps.

    Position spot = TankPosition(bot, room, boss, final, primary);
    if (Tactic move = room.Approach(bot, spot, 1.5f); move.response == Response::Move)
        return move;

    if (standby)
    {
        auto const& threat = boss->GetThreatManager();
        if (threat.GetThreat(bot) >= 0.75f * threat.GetThreat(raid.tank))
            return { Response::PauseDamage, {}, {} };
    }
    if (!standby && (!room.pullAway || primary))
        if (Tactic tag = CastAvailable(ai, target, { 23922, 35395, 33878, 49998, 20271, 31935, 57755, 16857, 45477, 47541 });
            tag.response == Response::Cast)
            return tag;
    if (primary && (room.add || !room.eyes.empty()))
        if (Tactic sweep = HandleSwarm(ai, 2, nullptr); sweep.response == Response::Cast)
            return sweep;
    return Tactic::Focus(target);
}

Position Formation(Player* bot, Raid const& raid, Room const& room, Creature* boss, Creature* target)
{
    // Wait in the hall for the opening pull instead of chasing up the stairs.
    if (boss->GetPositionY() < TankSpot.GetPositionY() && boss->GetDistance(bot) > 34.0f && !FinalPhase(boss))
        return Center;
    float back = boss->GetAngle(&Pool);
    if (raid.tank && !raid.tank->GetSession()->IsBot() && boss->GetVictim() == raid.tank)
        back = raid.tank->GetAngle(boss);

    if (!raid.atRange)
    {
        if (target != boss)
            back = target->GetAngle(boss);
        return Offset(*target, back, bot->GetMeleeRange(target) - 1.8f);
    }

    bool spread = room.add && !room.pullAway;
    float width = spread ? 2.5f : 0.5f;
    float angle = back + width * ((raid.slot + 0.5f) / std::max(raid.ranged, 1u) - 0.5f);
    float distance = spread ? (raid.slot % 2 ? 14.0f : 21.0f) : 11.0f;
    Position spot = Offset(*boss, angle, distance);
    if (target != boss && target->GetExactDist2d(spot) > 29.0f)
        spot = Offset(*target, target->GetAngle(&spot), 26.0f);
    return spot;
}
}

bool CheckChogallInterrupt(PlayerbotAI* ai)
{
    Creature* boss = ActiveBoss(ai);
    if (!boss)
        return false;

    Player* bot = ai->GetBot();
    // Conversion is a real channeled spell. Let another player break
    // it instead of cancelling our own channel to move or resume DPS.
    if (EncounterAura(bot, Worshipping))
        return true;
    if (bot->HasUnitState(UNIT_STATE_LOST_CONTROL))
        return false;
    Tactic kick = InterruptCast(ai, boss);
    if (kick.response != Response::Cast)
        return false;
    Unit* victim = ai->GetUnit(kick.target);
    if (!victim)
        return false;
    if (bot->IsNonMeleeSpellCast(false, false, true))
        ai->InterruptSpell();
    if (!bot->HasInArc(Pi, victim))
        bot->SetOrientation(bot->GetAngle(victim));
    return ai->CastSpell(kick.spellId, victim);
}

bool BlockChogallAction(Player* bot, Action* action, Tactic const& tactic)
{
    if (EncounterAura(bot, Worshipping) || tactic.response == Response::TurnAway)
        return true;
    auto* cast = dynamic_cast<CastSpellAction*>(action);
    if (!cast)
        return false;
    std::string const spell = cast->getSpell();
    if (IsTank(bot) && (spell == "battle stance" || spell == "berserker stance" || spell == "cat form" ||
        spell == "unholy presence" || spell == "frost presence"))
        return true;
    if (spell == "kick" || spell == "pummel" || spell == "mind freeze" || spell == "rebuke" || spell == "wind shear" ||
        spell == "counterspell" || spell == "silencing shot" || spell == "skull bash" || spell == "rallying cry" ||
        spell == "divine guardian" || spell == "tranquility" || spell == "divine hymn" || spell == "spirit link totem")
        return true;
    if (Unit* target = cast->GetTarget())
    {
        if (target->IsPlayer())
            return EncounterAura(target, Worshipping) || (target->HasAura(Absolute) && dynamic_cast<CastHealingSpellAction*>(cast));
        if (tactic.response == Response::Focus && bot->IsHostileTo(target) && target->GetGUID() != tactic.target)
            return true;
    }
    return false;
}

Tactic HandleChogall(PlayerbotAI* ai)
{
    Creature* boss = ActiveBoss(ai);
    if (!boss)
        return {};
    Player* bot = ai->GetBot();
    if (EncounterAura(bot, Worshipping))
        return Tactic::Hold();

    auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
    if (!trigger)
        return {};
    bool final = FinalPhase(boss);
    Room room(bot, boss, *trigger, final);
    if (Tactic move = Avoid(bot, room.hazards, &Center, 53.0f, 4.0f); move.response == Response::Move)
        return move;

    Raid raid(bot);
    if (Aura* warning = bot->GetAura(SicknessWarning))
    {
        if (warning->GetDuration() < 1700)
            return FaceAway(bot, raid);
        if (!IsTank(bot))
        {
            unsigned index = std::ranges::find(raid.players, bot) - raid.players.begin();
            float angle = boss->GetAngle(&Pool) + (index % 2 ? -1.0f : 1.0f) * (0.6f + 0.3f * (index / 2 % 4));
            Position outside = Offset(*boss, angle, 21.0f);
            if (Tactic move = room.Approach(bot, outside, 1.0f); move.response == Response::Move)
                return Tactic::Dodge(move.point);
            return FaceAway(bot, raid);
        }
    }
    if (Tactic kick = InterruptCast(ai, boss); kick.response == Response::Cast)
        return kick;

    // If ranged interrupts are unavailable, a free tank or melee
    // player can close for a kick. Hunters may need to step back for
    // Silencing Shot when the whole group is stacked.
    if (!final && !IsHealer(bot) && (!IsTank(bot) || (bot == raid.second && !room.add && boss->GetVictim() != bot)))
        for (Player* player : raid.players)
        {
            if (!EncounterAura(player, Worshipping) || InterruptPending(bot, player))
                continue;
            if (bot->HasSpell(34490) && !bot->GetSpellHistory()->HasCooldown(34490) && bot->GetDistance(player) < 6.0f)
                return room.Approach(bot, Offset(*player, boss->GetAngle(player), 10.0f), 1.0f);
            if (!raid.atRange && !bot->IsWithinMeleeRange(player))
                for (uint32 id : { 6552, 1766, 47528, 96231, 80965 })
                    if (bot->HasSpell(id) && !bot->GetSpellHistory()->HasCooldown(id))
                        return room.Approach(bot, *player, 2.0f);
        }

    if (final)
    {
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;
        if (!raid.covered && boss->HealthBelowPct(18))
            if (Tactic cd = CastAvailable(ai, bot, { 97462, 70940, 31821 }); cd.response == Response::Cast)
                return cd;
    }
    if (bot == raid.tank || bot == raid.second)
        if (Tactic tank = Tank(ai, raid, room, boss, final); tank.response != Response::None)
            return tank;

    bool healer = IsHealer(bot);
    Creature* target = boss;
    if (healer)
    {
        if (Tactic heal = Heal(ai, raid, boss, final); heal.response == Response::Cast)
            return heal;
    }
    else if (raid.atRange && !room.blood.empty())
        target = Priority(room.blood, bot);
    else if (!room.eyes.empty())
        target = Priority(room.eyes, boss);
    else if (room.add && room.finish && room.add->HasReactState(REACT_AGGRESSIVE))
    {
        float distance = room.add->GetExactDist2d(boss);
        Unit* victim = room.add->GetVictim();
        if ((raid.atRange || distance < 12.0f) && victim &&
            (victim == raid.second || victim == raid.tank || distance < 15.0f))
            target = room.add;
    }

    if (raid.atRange && !healer && room.corpse && Casting(boss) == Fester)
        if (Tactic trap = LaunchIceTrap(ai, room.corpse); trap.response == Response::Cast)
            return trap;

    if (room.add && room.pullAway && target != room.add && bot->GetVictim() == room.add)
        return { Response::PauseDamage, {}, {}, 0, true };
    if (target == boss && !healer && raid.tank)
    {
        auto const& threat = boss->GetThreatManager();
        if (boss->GetVictim() == bot || (raid.tank->GetSession()->IsBot() &&
            threat.GetThreat(bot) > 0.9f * threat.GetThreat(raid.tank)))
            return { Response::PauseDamage, {}, {} };
    }

    // Never delay a ranged switch to Blood for a tidy formation. Stop
    // at firing range and leave room for the Hunter's minimum range.
    if (target->GetEntry() == Blood)
    {
        float distance = bot->GetExactDist2d(target);
        if (distance > 29.0f || distance < 8.0f)
        {
            Position spot = Offset(*target, target->GetAngle(bot), distance > 29.0f ? 25.0f : 12.0f);
            if (Tactic move = room.Approach(bot, spot, 1.0f); move.response == Response::Move)
                return move;
        }
    }
    else
    {
        Position spot = Formation(bot, raid, room, boss, target);
        if (Tactic move = room.Approach(bot, spot, raid.atRange ? 2.5f : 1.2f); move.response == Response::Move)
            return move;
    }
    if (healer)
        return Tactic::Hold();

    if (target->GetEntry() == Blood || target->GetEntry() == Creation)
        if (Tactic burst = Cleave(ai, target, room, raid.atRange); burst.response != Response::None)
            return burst;
    if (final)
        if (Tactic burn = BurstDamage(ai, target); burn.response == Response::Cast)
            return burn;
    return Tactic::Focus(target);
}
}

// On normal only one Adherent can launch a Crash at a time. A missile
// can outlive its caster, so associate the warning with the current boss.
class ChogallBotSpells : public AllSpellScript
{
public:
    ChogallBotSpells() : AllSpellScript("playerbots_chogall") { }

    void OnSpellCast(Spell* spell, WorldObject* caster, SpellInfo const* info, bool /*skipCheck*/) override
    {
        if ((info->Id != 81685 && info->Id != 93178) || caster->GetEntry() != 43622 || !spell->m_targets.HasDst() ||
            caster->GetMapId() != 671 || caster->GetMap()->IsHeroic())
            return;
        InstanceScript* instance = caster->GetInstanceScript();
        if (!instance || instance->GetBossState(3) != IN_PROGRESS)
            return;
        Creature* boss = instance->GetCreature(3);
        if (!boss)
            return;

        std::vector<Player*> players;
        caster->GetPlayerListInGrid(players, 125.0f);
        for (Player* player : players)
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(player))
                if (auto* trigger = dynamic_cast<CataclysmDungeons::EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter")))
                    trigger->WarnOfGroundImpact(boss->GetGUID(), *spell->m_targets.GetDstPos(), Milliseconds(spell->GetDelayMoment() + 250));
    }
};

void AddChogallBotScripts()
{
    new ChogallBotSpells();
}
