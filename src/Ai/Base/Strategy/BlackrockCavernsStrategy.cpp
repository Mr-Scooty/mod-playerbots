/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "BlackrockCavernsStrategy.h"

#include "CataclysmDungeonStrategy.h"
#include "Creature.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "PathGenerator.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellMgr.h"
#include "WorldSession.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace
{
constexpr uint32 BlackrockCaverns = 645;
constexpr uint32 KarshSteelbender = 39698;
constexpr uint32 QuicksilverArmor = 75842;
constexpr uint32 SuperheatedArmor = 75846;
Position const MoltenStream = { 237.2951f, 784.7761f, 95.99241f };
constexpr float StreamRadius = 5.0f;

Unit* GetTankedKarsh(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Group* group = bot->GetGroup();
    if (!group || !bot->FindMap() || bot->GetMapId() != BlackrockCaverns ||
        ai->HasStrategy("stay", BOT_STATE_COMBAT))
        return nullptr;

    // Keep moving if the tank briefly targets an add. Only the player
    // Karsh is actually chasing can steer him through the stream.
    Unit* boss = nullptr;
    for (Unit* attacker : bot->getAttackers())
        if (attacker->GetEntry() == KarshSteelbender && attacker->IsAlive())
        {
            boss = attacker;
            break;
        }

    if (!boss)
        return nullptr;

    uint8 roles = group->isLFGGroup() ? group->GetLfgRoles(bot->GetGUID()) : 0;
    if (roles & (lfg::PLAYER_ROLE_TANK | lfg::PLAYER_ROLE_DAMAGE | lfg::PLAYER_ROLE_HEALER))
        return (roles & lfg::PLAYER_ROLE_TANK) ? boss : nullptr;

    return PlayerbotAI::IsTank(bot) ? boss : nullptr;
}

bool IsCrossing(Player* tank, AiObjectContext* context)
{
    return tank->GetMotionMaster()->GetCurrentMovementGeneratorType() == POINT_MOTION_TYPE &&
           AI_VALUE(LastMovement&, "last movement").priority == MovementPriority::MOVEMENT_FORCED;
}

bool NeedsMove(Player* tank, Unit* boss)
{
    if (boss->HasAura(QuicksilverArmor))
        return true;

    // If the pull was interrupted, finish taking him out of the fire.
    return boss->HasAura(sSpellMgr->GetSpellIdForDifficulty(SuperheatedArmor, boss)) &&
           boss->IsInDist2d(&MoltenStream, StreamRadius) &&
           tank->IsInDist2d(&MoltenStream, StreamRadius + tank->GetCombatReach() + boss->GetCombatReach() + 1.0f);
}

class KarshMovementMultiplier : public Multiplier
{
public:
    explicit KarshMovementMultiplier(PlayerbotAI* ai) : Multiplier(ai, "karsh movement") {}

    float GetValue(Action* action) override
    {
        std::string const name = action->getName();
        if (name != "tank face" && name != "reach melee" && name != "charge" && name != "pull back" &&
            name != "set facing" && name != "tank assist")
            return 1.0f;

        // Don't turn the tank back towards Karsh halfway through a pass.
        if (GetTankedKarsh(botAI) && (name == "tank face" || IsCrossing(bot, context)))
            return 0.0f;

        return 1.0f;
    }
};
}

void BlackrockCavernsStrategy::InitTriggers(std::vector<TriggerNode*>& triggers)
{
    triggers.push_back(new TriggerNode("karsh armor", { NextAction("position karsh", ACTION_RAID) }));
}

void BlackrockCavernsStrategy::InitMultipliers(std::vector<Multiplier*>& multipliers)
{
    multipliers.push_back(new KarshMovementMultiplier(botAI));
}

bool KarshArmorTrigger::IsActive()
{
    Unit* boss = GetTankedKarsh(botAI);
    return boss && !IsCrossing(bot, context) && NeedsMove(bot, boss) && botAI->CanMove();
}

bool PositionKarshAction::Execute(Event /*event*/)
{
    Unit* boss = GetTankedKarsh(botAI);
    if (!boss || IsCrossing(bot, context) || !NeedsMove(bot, boss))
        return false;

    // Move across the fountain in one pass. Leave room for both combat
    // reaches so Karsh stops beyond the stream. Hold until his armor cools.
    float angle = boss->HasAura(QuicksilverArmor) ? boss->GetAngle(&MoltenStream) : MoltenStream.GetAngle(bot);
    float radius = StreamRadius + bot->GetCombatReach() + boss->GetCombatReach() + 3.0f;
    float x = MoltenStream.GetPositionX() + std::cos(angle) * radius;
    float y = MoltenStream.GetPositionY() + std::sin(angle) * radius;
    return MoveTo(BlackrockCaverns, x, y, MoltenStream.GetPositionZ(), false, false, false, true,
                  MovementPriority::MOVEMENT_FORCED);
}

namespace CataclysmDungeons
{
namespace
{
enum BlackrockEncounters
{
    Romogg = 0,
    Corla  = 1
};

enum BlackrockCreatures
{
    EvolvedZealot = 39987,
    Quake         = 40401,
    ChainsOfWoe   = 40447,
    Zealot        = 50284,
    AngeredEarth  = 50376
};

enum BlackrockSpells
{
    BurrowVisual   = 75379,
    Skullcracker   = 75543,
    WoundingStrike = 75571,
    NetherBeam     = 75706,
    DarkCommand    = 75823,
    ShadowStrike   = 82362,
    Evolution      = 87378
};

// From the edge of the pit, the closest point outside Skullcracker can
// require a long detour. Try straight out first, then paths to either side.
Tactic EscapeSkullcracker(Player* bot, Creature* boss)
{
    float const outward = boss->GetAngle(bot);
    float const radius = 17.0f;
    float shortest = std::numeric_limits<float>::max();
    Tactic result;
    for (int i = 0; i < 24; ++i)
    {
        int offset = i % 2 ? (i + 1) / 2 : -i / 2;
        float angle = outward + offset * float(M_PI) / 12.0f;
        float x = boss->GetPositionX() + radius * std::cos(angle);
        float y = boss->GetPositionY() + radius * std::sin(angle);
        if (bot->GetExactDist2d(x, y) >= shortest)
            break;

        float z = bot->GetMapHeight(x, y, boss->GetPositionZ() + 4.0f, true, 10.0f);
        if (!std::isfinite(z) || std::abs(z - boss->GetPositionZ()) > 4.0f)
            continue;

        PathGenerator path(bot);
        if (!path.CalculatePath(x, y, z) || path.GetPathType() != PATHFIND_NORMAL)
            continue;
        auto const& points = path.GetPath();
        if (points.size() < 2 || boss->GetExactDist2d(points.back().x, points.back().y) < 16.0f)
            continue;

        float length = 0.0f;
        for (size_t j = 1; j < points.size(); ++j)
            length += (points[j] - points[j - 1]).length();
        if (length < shortest)
        {
            shortest = length;
            result = Tactic::Dodge({ x, y, z });
            if (length <= radius - bot->GetExactDist2d(boss) + 1.0f)
                break;
        }
    }

    if (result.response == Response::Move)
        return result;
    return Avoid(bot, { { boss->GetPosition(), 16.0f } });
}

Tactic HandleAngeredEarth(PlayerbotAI* ai, Creature* boss, std::vector<Hazard> const& hazards)
{
    Player* bot = ai->GetBot();
    if (!bot->IsInCombatWith(boss) || !boss->GetVictim() || !bot->IsValidAttackTarget(boss))
        return {};

    if (!IsTank(bot))
    {
        // Bring loose elementals to the tank. Finish the current cast
        // unless the group has to escape Quake or Skullcracker.
        if (Player* tank = boss->GetVictim()->ToPlayer())
            if (IsTank(tank) && bot->GetExactDist(tank) > 6.0f && ClearApproach(*bot, *tank, hazards))
                for (Unit* attacker : bot->getAttackers())
                    if (attacker->GetEntry() == AngeredEarth)
                        return PositionAt(bot, *tank);

        if (IsHealer(bot))
            return {};

        if (Tactic haste = PartyHaste(ai); haste.response != Response::None)
            return haste;
        if (Tactic burst = BurstDamage(ai, boss); burst.response != Response::None)
            return burst;

        // Keep combo points on Rom'ogg while cleaving the pack.
        if (bot->getClass() == CLASS_ROGUE)
            return Tactic::Focus(boss);

        return {};
    }

    if (boss->GetVictim() != bot)
        if (Tactic taunt = CastAvailable(ai, boss, { 355, 6795, 62124, 56222 }); taunt.response != Response::None)
            return taunt;

    if (EncounterAura(bot, WoundingStrike) || bot->HealthBelowPct(50))
        if (Tactic defend = TankCooldown(ai, bot->HealthBelowPct(50)); defend.response != Response::None)
            return defend;

    // Pick up nearby adds with area attacks. Chasing them individually
    // can drag the boss through the party and cost the tank aggro.
    std::vector<Creature*> adds;
    bot->GetCreatureListWithEntryInGrid(adds, AngeredEarth, 8.0f);
    Player* ally = nullptr;
    uint32 nearby = 0;
    for (Creature* add : adds)
        if (add->IsAlive() && add->GetVictim() && bot->GetExactDist(add) < 8.0f)
        {
            ++nearby;
            if (add->GetVictim() != bot && !ally)
                ally = add->GetVictim()->ToPlayer();
        }

    if (Tactic gather = HandleSwarm(ai, nearby, ally); gather.response != Response::None)
        return gather;
    if (nearby >= 3)
        if (Tactic stun = CastAvailable(ai, bot, { 46968 }); stun.response != Response::None)
            return stun;

    return Tactic::Focus(boss);
}

Tactic BlockBeam(Player* bot, Creature* boss)
{
    // Keep assignments stable across movement and brief fears. Ranged
    // players and healers can still do their job while blocking a beam.
    std::vector<Player*> blockers;
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (ally->IsAlive() && ally->GetSession()->IsBot() && !IsTank(ally) &&
                ally->IsWithinDistInMap(boss, 70.0f))
                blockers.push_back(ally);

    std::stable_partition(blockers.begin(), blockers.end(), [](Player* ally)
    {
        return IsHealer(ally) || PlayerbotAI::IsRanged(ally, true);
    });
    auto index = std::find(blockers.begin(), blockers.end(), bot);
    if (index == blockers.end())
        return {};

    std::vector<Creature*> zealots;
    boss->GetCreatureListWithEntryInGrid(zealots, Zealot, 50.0f);
    std::size_t slot = index - blockers.begin();
    if (slot >= zealots.size())
        return {};

    std::sort(zealots.begin(), zealots.end(), [](Creature* a, Creature* b)
    {
        return a->GetPositionX() < b->GetPositionX();
    });
    Creature* zealot = zealots[slot];
    if (!zealot->HasAura(NetherBeam))
        return {};

    // The spell searches a narrow cone directly behind the kneeling
    // zealot. Step out early enough to let our 15-second debuff expire.
    float angle = zealot->GetOrientation();
    Position intercept{ zealot->GetPositionX() - 5.0f * std::cos(angle),
        zealot->GetPositionY() - 5.0f * std::sin(angle), zealot->GetPositionZ() };
    Aura const* stacks = bot->GetAura(Evolution);
    if (stacks && stacks->GetStackAmount() >= 82)
    {
        if (bot->GetExactDist2d(intercept) > 2.0f)
            return IsHealer(bot) || PlayerbotAI::IsRanged(bot, true) ? Tactic::Hold() : Tactic{};

        Position clear{ intercept.GetPositionX() + 3.0f * std::sin(angle),
            intercept.GetPositionY() - 3.0f * std::cos(angle), intercept.GetPositionZ() };
        return TakeCover(bot, clear, 0.5f);
    }

    return TakeCover(bot, intercept, 0.3f);
}
}

Tactic HeroicBlackrockCaverns(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (instance->GetBossState(Romogg) == IN_PROGRESS)
    {
        Creature* boss = instance->GetCreature(Romogg);
        if (!boss)
            return {};

        if (Creature* chain = bot->FindNearestCreature(ChainsOfWoe, 40.0f))
            if (bot->IsValidAttackTarget(chain))
            {
                // The chain is a single target, even in a room full of adds.
                if (bot->getClass() == CLASS_MAGE)
                    if (Tactic blast = CastAvailable(ai, chain, { 30451, 2136 }); blast.response != Response::None)
                        return blast;
                return Tactic::Focus(chain);
            }

        if (Casting(boss) == Skullcracker)
        {
            if (bot->GetExactDist2d(boss) >= 16.0f)
                return Tactic::Hold();

            // Root the elementals inside the blast, leaving enough time to escape.
            Spell* cast = boss->GetCurrentSpell(CURRENT_GENERIC_SPELL);
            if (bot->HasSpell(122) && cast && cast->GetRemainingCastTime() > 4500 &&
                FindEnemy(bot, AngeredEarth, 10.0f))
                if (Tactic nova = CastAvailable(ai, bot, { 122 }); nova.response != Response::None)
                    return nova;

            return EscapeSkullcracker(bot, boss);
        }

        // The Quake summon outlives the ground rupture. Once Burrow
        // Visual has triggered, melee can safely return to this spot.
        std::vector<Hazard> hazards;
        std::vector<Creature*> cracks;
        bot->GetCreatureListWithEntryInGrid(cracks, Quake, 20.0f);
        for (Creature* crack : cracks)
            if (EncounterAura(crack, BurrowVisual))
                hazards.push_back({ crack->GetPosition(), 4.0f });
        if (Tactic escape = Avoid(bot, hazards); escape.response != Response::None)
            return escape;

        return HandleAngeredEarth(ai, boss, hazards);
    }

    if (instance->GetBossState(Corla) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Corla))
        {
            if (Casting(boss) == DarkCommand)
                if (Tactic kick = Interrupt(ai, boss); kick.response != Response::None)
                    return kick;

            Creature* evolved = FindEnemy(bot, EvolvedZealot, 45.0f);
            if (evolved && Casting(evolved) == ShadowStrike)
                if (Tactic kick = Interrupt(ai, evolved); kick.response != Response::None)
                    return kick;

            if (IsHealer(bot))
                for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
                    if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
                        if (ally->IsAlive() && EncounterAura(ally, DarkCommand))
                            if (Tactic dispel = DispelAlly(ai, ally); dispel.response != Response::None)
                                return dispel;

            if (!IsTank(bot))
                if (Tactic block = BlockBeam(bot, boss); block.response != Response::None)
                    return block;

            if (evolved && !IsHealer(bot))
                return Tactic::Focus(evolved);
        }

    return {};
}
}
