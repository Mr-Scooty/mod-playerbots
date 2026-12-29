/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */


#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "GameObject.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Transport.h"
#include "WorldSession.h"

namespace CataclysmDungeons
{
namespace
{
enum HallsEncounters
{
    Anhuur,
    Ptah,
    Anraphet,
    Isiset,
    Ammunae,
    Setesh,
    Rajh
};

enum HallsSpells
{
    ShieldOfLight       = 74938,
    ReverberatingHymn   = 75322,
    VeilOfSky           = 74133,
    VeilOfSkyTwo        = 74372,
    VeilOfSkyThree      = 74373,
    Supernova           = 74136,
    SummonSunOrb        = 80352,
    InfernoLeap         = 87653,
    Tranquility         = 75940,
    AntiMagicPrison     = 76903
};

bool ActiveBeacon(GameObject* beacon)
{
    return beacon && beacon->isSpawned() &&
           !beacon->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_IN_USE | GO_FLAG_NOT_SELECTABLE | GO_FLAG_LOCKED);
}

Tactic DisableBeacon(Player* bot, Creature* boss)
{
    // Use party slot order to give each side one runner. A single damage
    // bot can cover both switches, including after another runner dies.
    uint8 runners = 0;
    uint8 slot = 0;
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
    {
        Player* runner = bot->GetMap()->GetPlayer(member.guid);
        if (!runner || !runner->IsAlive() || !runner->GetSession()->IsBot() || IsTank(runner) || IsHealer(runner) ||
            runner->GetExactDist2d(boss) > 95.0f)
            continue;

        if (runner == bot)
            slot = runners + 1;
        ++runners;
    }

    if (!slot || slot > 2)
        return {};

    GameObject* east = boss->FindNearestGameObject(203133, 60.0f);
    GameObject* west = boss->FindNearestGameObject(203136, 60.0f);
    GameObject* beacon = slot == 1 ? east : west;
    if (runners == 1 && !ActiveBeacon(beacon))
        beacon = west;
    if (!ActiveBeacon(beacon))
        return {};

    if (beacon->IsWithinDistInMap(bot))
        return Tactic::UseObject(beacon);

    if (bot->GetPositionZ() > 72.0f)
    {
        // Approach the open side of the platform first. A direct path to
        // the switch would go all the way back up the bridge and down the stairs.
        bool right = beacon == east;
        Position edge{ right ? -625.7f : -655.7f, 339.5f, 77.8f };
        if (bot->GetExactDist2d(edge) > 1.1f)
            return Tactic::Move(edge);

        float x = right ? -612.0f : -669.0f;
        float floor = bot->GetMapHeight(x, 340.0f, 57.0f, true, 9.0f);
        if (std::isfinite(floor) && std::abs(floor - 54.0f) < 3.0f)
            return Tactic::Jump({ x, 340.0f, floor });
    }

    return Tactic::Move(beacon->GetPosition());
}

Tactic TempleGuardian(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    if (bot->GetExactDist2d(boss) > 95.0f)
        return {};

    if (bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();

    if (boss->HasAura(ShieldOfLight))
    {
        if (!IsTank(bot) && !IsHealer(bot))
            if (Tactic tactic = DisableBeacon(bot, boss); tactic.response != Response::None)
                return tactic;
    }
    else if (Casting(boss) == ReverberatingHymn)
    {
        if (Tactic interrupt = Interrupt(ai, boss); interrupt.response != Response::None)
            return interrupt;
    }

    // Let the navmesh take runners back by the stairs.
    if (bot->GetPositionZ() < 72.0f)
        return Tactic::Move({ -641.0f, 336.0f, 77.8f });

    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, 40283, 5.0f); // Burning Light
    return Avoid(bot, hazards);
}

// Neither a Water Bubble nor an energizing Seedling Pod needs a victim.
Creature* FindObjective(Player* bot, uint32 entry, float range)
{
    std::vector<Creature*> objectives;
    bot->GetCreatureListWithEntryInGrid(objectives, entry, range);
    Creature* result = nullptr;
    for (Creature* objective : objectives)
        if (objective->IsAlive() && bot->IsValidAttackTarget(objective) && bot->IsWithinLOSInMap(objective))
            if (float distance = bot->GetDistance(objective); distance < range)
            {
                result = objective;
                range = distance;
            }
    return result;
}

Tactic Earthrager(Player* bot, Creature* boss)
{
    if (!boss->HasAura(75519)) // Earthstorm
        return {};

    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, 40503, 7.0f); // Quicksand
    if (Tactic avoid = Avoid(bot, hazards); avoid.response == Response::Move)
        return avoid;

    if (!IsHealer(bot))
        for (uint32 entry : { 40450, 40458 }) // Dustbone Horror, Jeweled Scarab
            if (Creature* add = FindEnemy(bot, entry, 80.0f))
                return Tactic::Focus(add);
    return {};
}

Tactic ConstructOfMagic(PlayerbotAI* ai, Creature* boss)
{
    if (Casting(boss) == Supernova)
        return Tactic::TurnAway(boss);

    Tactic dispel = DispelBossAura(ai, boss, { VeilOfSky, VeilOfSkyTwo, VeilOfSkyThree });
    if (dispel.response != Response::None)
        return dispel;

    Player* bot = ai->GetBot();
    if (!IsHealer(bot))
    {
        // Each split ends on one death. Focus the same aspect and eliminate
        // party-wide Astral Rain before Celestial Call and Veil of Sky.
        for (uint32 entry : { 39720, 39721, 39722 })
            if (Creature* image = FindEnemy(bot, entry, 75.0f))
                return Tactic::Focus(image);

        if (!IsTank(bot))
            if (Creature* familiar = FindEnemy(bot, 39795, 45.0f))
                return Tactic::Focus(familiar);
    }

    return {};
}

Tactic ConstructOfLife(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    std::vector<Creature*> spores;
    bot->GetCreatureListWithEntryInGrid(spores, 40585, 24.0f);
    for (Creature* spore : spores)
        if (spore->HasAura(75701)) // Spore Cloud persists on the corpse
            hazards.push_back({ spore->GetPosition(), 7.0f });

    if (Tactic avoid = Avoid(bot, hazards); avoid.response == Response::Move)
        return avoid;

    if (Casting(boss) == 76043) // Wither
        if (Tactic interrupt = Interrupt(ai, boss); interrupt.response != Response::None)
            return interrupt;

    if (!IsHealer(bot))
    {
        if (!IsTank(bot))
            if (Creature* pod = FindObjective(bot, 40550, 60.0f))
                return Tactic::Focus(pod);

        for (uint32 entry : { 40620, 40630 }) // Bloodpetal Blossom, Bloodpetal Sprout
            if (Creature* add = FindEnemy(bot, entry, 45.0f))
                return Tactic::Focus(add);
    }
    return {};
}

Tactic ConstructOfDestruction(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, 41041, 5.0f); // Chaos Blast
    AddHazards(bot, hazards, 41168, 3.5f); // Reign of Chaos
    AddHazards(bot, hazards, 41126, 4.0f); // Chaos Seed
    Tactic avoid = Avoid(bot, hazards);
    if (avoid.response == Response::Move)
        return avoid;

    Creature* seeker = FindEnemy(bot, 41148, 65.0f);
    if (seeker && Casting(seeker) == AntiMagicPrison)
        if (Tactic interrupt = Interrupt(ai, seeker); interrupt.response != Response::None)
            return interrupt;

    // Setesh ignores threat. On normal the portal is untargetable and the
    // tank should hold the shielded sentinel while others kill seekers.
    if (IsTank(bot))
        if (Creature* sentinel = FindEnemy(bot, 41208, 70.0f))
            return Tactic::Focus(sentinel);

    if (!IsHealer(bot))
    {
        if (seeker)
            return Tactic::Focus(seeker);
        if (Creature* wurm = FindEnemy(bot, 41212, 55.0f))
            return Tactic::Focus(wurm);
    }
    return avoid;
}

Tactic ConstructOfSun(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    uint32 spell = Casting(boss);
    if (spell == SummonSunOrb || spell == InfernoLeap)
        if (Tactic interrupt = Interrupt(ai, boss); interrupt.response != Response::None)
            return interrupt;

    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, 39635, 5.5f); // Solar Winds
    AddHazards(bot, hazards, 47040, 11.0f); // Inferno Leap
    // The marker can outlive the orb. Return to melee once it has landed.
    if (boss->FindNearestCreature(40835, 100.0f))
        AddHazards(bot, hazards, 40927, 14.0f);

    Tactic avoid = Avoid(bot, hazards);
    if (avoid.response == Response::None && spell == 76352 && !IsHealer(bot)) // Blessing of the Sun
        return Tactic::Focus(boss);
    return avoid;
}

Tactic VaultAndGuards(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (!bot->IsInCombat())
        return {};

    if (!bot->HasAura(77336))
        if (Creature* bubble = FindObjective(bot, 41257, 55.0f))
            return Tactic::Focus(bubble);

    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, 41264, 8.0f); // Aqua Bomb
    AddHazards(bot, hazards, 41245, 4.0f); // Whirling Winds
    AddHazards(bot, hazards, 44015, 4.0f); // Energy Flux
    if (Creature* anomaly = FindEnemy(bot, 40170, 14.0f))
        if (anomaly->GetAuraCount(74881) >= 9 || Casting(anomaly) == 74888)
            hazards.push_back({ anomaly->GetPosition(), 11.0f });

    Tactic avoid = Avoid(bot, hazards);
    if (avoid.response == Response::Move)
        return avoid;

    for (uint32 entry : { 40715, 41371 })
        if (Creature* caster = FindEnemy(bot, entry, 45.0f))
            if (Casting(caster) == Tranquility || Casting(caster) == AntiMagicPrison)
                if (Tactic interrupt = Interrupt(ai, caster); interrupt.response != Response::None)
                    return interrupt;

    return avoid;
}

GameObject* MakersLift(Player* bot, TransportBase* transport)
{
    if (!transport)
        return nullptr;

    GameObject* lift = bot->GetMap()->GetGameObject(transport->GetTransportGUID());
    return lift && lift->GetEntry() == 207547 ? lift : nullptr;
}

GameObject* LeadersLift(PlayerbotAI* ai)
{
    Player* leader = ai->GetMaster();
    if (!leader || !leader->IsInWorld() || leader->GetMap() != ai->GetBot()->GetMap())
        return nullptr;

    return MakersLift(ai->GetBot(), leader->GetTransport());
}

bool AtLanding(GameObject* lift)
{
    float z = lift->GetPositionZ();
    return std::abs(z - 79.3f) < 0.8f || std::abs(z - 330.1f) < 0.8f || std::abs(z - 418.7f) < 0.8f;
}

bool OnLanding(Player* bot, GameObject* lift)
{
    return lift && AtLanding(lift) && std::abs(bot->GetPositionZ() - lift->GetPositionZ()) <= 2.0f &&
           bot->GetExactDist2d(lift) <= 36.0f;
}

GameObject* ExitLanding(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    Player* leader = ai->GetMaster();
    if (!leader || !leader->IsInWorld() || leader->GetMap() != bot->GetMap() || leader->GetTransport() ||
        std::abs(bot->GetPositionZ() - leader->GetPositionZ()) > 3.0f)
        return nullptr;

    GameObject* lift = bot->FindNearestGameObject(207547, 36.0f);
    if (OnLanding(bot, lift) && leader->GetExactDist2d(lift) > 23.0f &&
        (bot->GetExactDist2d(lift) < 25.0f || bot->GetExactDist2d(leader) < 8.0f))
        return lift;

    return nullptr;
}

Tactic FollowOntoLift(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (MakersLift(bot, bot->GetTransport()) || OnLanding(bot, LeadersLift(ai)) || ExitLanding(ai))
        return Tactic::Hold();

    return {};
}

bool WalkOnDeck(PlayerbotAI* ai, GameObject* lift, float angle, float radius)
{
    Player* bot = ai->GetBot();
    Position edge{ lift->GetPositionX() + radius * std::cos(angle), lift->GetPositionY() + radius * std::sin(angle),
                   lift->GetPositionZ() + 0.5f };
    if (!ai->CanMove() || !bot->IsWithinLOS(edge.GetPositionX(), edge.GetPositionY(), edge.GetPositionZ() + 1.0f))
        return false;

    bot->GetMotionMaster()->Clear();
    bot->GetMotionMaster()->MovePoint(0, edge, false);
    return true;
}

}

// The regular transport scan handles moving boats. The lift is a static
// transport with local passenger offsets normally supplied by a client.
bool UpdateMakersLift(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (GameObject* lift = MakersLift(bot, bot->GetTransport()))
    {
        if (!AtLanding(lift) || (LeadersLift(ai) == lift && bot->GetExactDist2d(lift) <= 25.0f))
            return true;
        bot->GetTransport()->RemovePassenger(bot);
    }

    if (!bot->IsAlive() || bot->IsInCombat() || bot->GetTransport() || bot->GetVehicle() || bot->IsBeingTeleported())
        return false;

    GameObject* lift = LeadersLift(ai);
    if (ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return false;

    if (!lift)
    {
        if (GameObject* landing = ExitLanding(ai))
            if (bot->GetExactDist2d(landing) < 25.0f)
                return WalkOnDeck(ai, landing, landing->GetAngle(ai->GetMaster()), 28.0f);
        return false;
    }

    if (!OnLanding(bot, lift))
        return false;

    if (bot->GetExactDist2d(lift) > 21.0f)
    {
        // There is no navmesh on the movable deck. Walk the last few yards
        // directly, only while the deck is level with this landing.
        return WalkOnDeck(ai, lift, lift->GetAngle(bot), 17.0f);
    }

    bot->GetMotionMaster()->Clear();
    bot->StopMoving();
    TransportBase* transport = lift->ToTransportBase();
    Position& offset = bot->m_movementInfo.transport.pos;
    offset.Relocate(bot);
    float orientation = offset.GetOrientation();
    transport->CalculatePassengerOffset(offset.m_positionX, offset.m_positionY, offset.m_positionZ, &orientation);
    offset.SetOrientation(orientation);
    transport->AddPassenger(bot);
    return true;
}

Tactic HallsOfOrigination(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (instance->GetBossState(Anhuur) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Anhuur))
            return TempleGuardian(ai, boss);

    if (instance->GetBossState(Ptah) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Ptah))
            return Earthrager(bot, boss);

    if (instance->GetBossState(Anraphet) == IN_PROGRESS)
    {
        std::vector<Hazard> hazards;
        AddHazards(bot, hazards, 41144, 7.0f); // Alpha Beams
        return Avoid(bot, hazards);
    }

    if (instance->GetBossState(Isiset) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Isiset))
            return ConstructOfMagic(ai, boss);

    if (instance->GetBossState(Ammunae) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Ammunae))
            return ConstructOfLife(ai, boss);

    if (instance->GetBossState(Setesh) == IN_PROGRESS)
        return ConstructOfDestruction(ai);

    if (instance->GetBossState(Rajh) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Rajh))
            return ConstructOfSun(ai, boss);

    return bot->IsInCombat() ? VaultAndGuards(ai) : FollowOntoLift(ai);
}
}
