/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */


#include "CataclysmDungeonStrategy.h"

#include "AllSpellScript.h"
#include "Creature.h"
#include "GameObject.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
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
    DivineReckoning     = 75592,
    EarthSpikeWarning   = 94974,
    VeilOfSky           = 74133,
    VeilOfSkyTwo        = 74372,
    VeilOfSkyThree      = 74373,
    Supernova           = 74136,
    SummonSunOrb        = 80352,
    InfernoLeap         = 87653,
    Tranquility         = 75940,
    AntiMagicPrison     = 76903,
    Fireball            = 89538,
    MoltenBarrier       = 89542,
    RuneOfHealing       = 89548,
    CurseOfRunecaster   = 89551,
    PactOfDarkness      = 89560,
    ChargedShot         = 89571,
    ChargedShotWarning  = 89574
};

constexpr uint32 PitViper = 39444;
Position const AnhuurPlatform = { -641.0f, 336.0f, 77.8f };
Position const AnhuurBridge = { -641.0f, 371.0f, 81.7f };
Position const AnhuurSteps = { -641.0f, 351.0f, 78.0f };

bool RunnersOnStairs(Player* bot)
{
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* player = bot->GetMap()->GetPlayer(member.guid))
            if (player != bot && player->IsAlive() && player->IsInCombat() && !IsHealer(player) && !IsTank(player) &&
                player->GetExactDist2d(AnhuurPlatform) < 90.0f &&
                (player->GetPositionZ() < 72.0f || player->GetPositionY() > 365.0f))
                return true;

    return false;
}

Tactic HandleReckoning(PlayerbotAI* ai, std::vector<Hazard>& hazards)
{
    Player* bot = ai->GetBot();
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
    {
        Player* marked = bot->GetMap()->GetPlayer(member.guid);
        if (!marked || !marked->IsAlive())
            continue;

        Aura* reckoning = marked->GetAura(DivineReckoning);
        if (!reckoning)
            continue;

        // The siphon heals Anhuur fivefold for each nearby target.
        if (Tactic dispel = DispelAlly(ai, marked); dispel.response != Response::None)
            return dispel;

        if (marked != bot && reckoning->GetDuration() <= 4000 && bot->GetExactDist(marked) < 18.0f)
            hazards.push_back({ marked->GetPosition(), 16.0f });
    }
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

Tactic FightVipers(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    std::vector<Creature*> vipers;
    bot->GetCreatureListWithEntryInGrid(vipers, PitViper, 14.0f);
    Creature* target = nullptr;
    Player* ally = nullptr;
    uint32 nearby = 0;
    for (Creature* viper : vipers)
    {
        if (!viper->IsAlive() || !viper->IsInCombat() || viper->GetExactDist(AnhuurSteps) > 15.0f ||
            !bot->IsValidAttackTarget(viper) || !bot->IsWithinLOSInMap(viper))
            continue;

        // Finish the wounded ones as a group. Only count those already
        // inside the radius of a point-blank attack for area damage.
        if (!target || viper->GetHealth() < target->GetHealth())
            target = viper;
        if (bot->GetExactDist(viper) < 8.0f)
        {
            ++nearby;
            if (Unit* victim = viper->GetVictim(); victim && victim != bot)
                if (Player* player = victim->ToPlayer(); player && player->GetGroup() == bot->GetGroup())
                    ally = player;
        }
    }

    if (!target)
        return {};

    if (Tactic control = HandleSwarm(ai, nearby, ally); control.response != Response::None || IsTank(bot))
        return control;

    return Tactic::Focus(target);
}

Tactic LeavePit(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    uint32 attackers = 0;
    for (Unit* enemy : bot->getAttackers())
        if (enemy->GetEntry() == PitViper)
            ++attackers;

    // A runner can have a whole pack on its back out of healing range.
    // Use escapes and instant defensives without stopping to fight.
    if (attackers)
    {
        if (bot->HasSpell(122) && FindEnemy(bot, PitViper, 9.0f))
            if (Tactic root = CastAvailable(ai, bot, { 122 }); root.response != Response::None)
                return root;

        if (Tactic escape = CastAvailable(ai, bot, { 2983, 1850 }); escape.response != Response::None)
            return escape;

        if (attackers >= 3 && !bot->HasAura(11426) && !bot->HasAura(74001))
            if (Tactic shield = CastAvailable(ai, bot, { 74001, 11426, 22812, 498, 48792, 30823 }); shield.response != Response::None)
                return shield;

        if (bot->HealthBelowPct(60))
            if (Tactic defend = CastAvailable(ai, bot, { 31224, 19263, 47585 }); defend.response != Response::None)
                return defend;
    }
    return Tactic::Move(AnhuurSteps);
}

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

        // Stay on Anhuur while waiting for rage or an interrupt cooldown.
        // Chasing a viper back up the bridge can put Pummel out of reach.
        if (IsTank(bot))
        {
            if (!bot->IsWithinMeleeRange(boss))
                return PositionAt(bot, *boss);
            if (bot->GetVictim() != boss && bot->IsValidAttackTarget(boss))
                return Tactic::Focus(boss);
            return Tactic::Hold();
        }
    }

    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, 40283, 5.0f); // Burning Light
    if (Tactic dispel = HandleReckoning(ai, hazards); dispel.response != Response::None)
        return dispel;
    if (Tactic dodge = Avoid(bot, hazards, &AnhuurPlatform, 24.0f, 5.0f); dodge.response != Response::None)
        return dodge;

    // From the altar the runners go out of healing range halfway up the
    // stairs. The middle of the bridge covers both landings and the tank.
    if (IsHealer(bot))
    {
        // A heal can pull the entire pack. Bring it to the tank as soon
        // as the vipers reach the bridge, even if one runner is behind.
        Creature* viper = FindEnemy(bot, PitViper, 26.0f);
        if (viper && bot->GetPositionZ() > 72.0f && viper->GetPositionZ() > 72.0f &&
            (viper->GetPositionY() < 382.0f || viper->GetVictim() == bot))
        {
            if (bot->GetExactDist2d(AnhuurSteps) > 3.0f)
                return Tactic::Dodge(AnhuurSteps);
            return Tactic::Hold();
        }
        if (boss->HasAura(ShieldOfLight) || RunnersOnStairs(bot))
        {
            if (bot->GetExactDist2d(AnhuurBridge) > 3.0f)
                return Tactic::Move(AnhuurBridge);
            return Tactic::Hold();
        }
    }

    if (IsTank(bot))
    {
        if (boss->HasAura(ShieldOfLight))
            return bot->IsWithinMeleeRange(boss) ? Tactic::Hold() : PositionAt(bot, *boss);

        // Meet the vipers coming down the bridge without chasing them all
        // the way to the top of the stairs with Anhuur in tow.
        if (bot->GetExactDist2d(AnhuurPlatform) > 20.0f)
            return Tactic::Move(AnhuurSteps);
        if (Tactic protect = FightVipers(ai); protect.response != Response::None)
            return protect;
        if (boss->GetVictim() == bot && RunnersOnStairs(bot))
        {
            if (bot->GetExactDist2d(AnhuurSteps) > 2.0f)
                return Tactic::Move(AnhuurSteps);
            if (!bot->GetVictim() && bot->IsWithinMeleeRange(boss) && bot->IsValidAttackTarget(boss))
                return Tactic::Focus(boss);
            return Tactic::Hold();
        }
    }

    // The stairs reach platform height on the far side of the pit. Finish
    // crossing the bridge before turning to fight the vipers in heal range.
    if (bot->GetPositionZ() < 72.0f || bot->GetExactDist2d(AnhuurPlatform) > 26.0f)
        return LeavePit(ai);

    if (!IsHealer(bot) && !IsTank(bot))
        if (Tactic viper = FightVipers(ai); viper.response != Response::None)
            return viper;

    // Target selection can still point to a dead viper or to Anhuur's
    // shield. Restart attacks as soon as a valid target is available.
    if (!bot->GetVictim() && !IsHealer(bot) && !boss->HasAura(ShieldOfLight) && bot->IsValidAttackTarget(boss))
        return Tactic::Focus(boss);

    return {};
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

// Earth Spike is a delayed missile aimed at a fixed location. There is
// no creature or aura to query between the warning and the impact.
class PtahSpellScript : public AllSpellScript
{
public:
    PtahSpellScript() : AllSpellScript("playerbots_ptah") { }

    void OnSpellCast(Spell* spell, WorldObject* caster, SpellInfo const* info, bool /*skipCheck*/) override
    {
        if (info->Id != EarthSpikeWarning || caster->GetMapId() != 644 || caster->GetMap()->IsHeroic() ||
            caster->GetEntry() != 39428 || !spell->m_targets.HasDst())
            return;

        std::vector<Player*> players;
        caster->GetPlayerListInGrid(players, 100.0f);
        for (Player* player : players)
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(player))
                if (auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter")))
                    trigger->WarnOfGroundImpact(caster->GetGUID(), *spell->m_targets.GetDstPos(), Milliseconds(spell->GetDelayMoment() + 300));
    }
};

Tactic Earthrager(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    if (auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter")))
        if (Position const* spike = trigger->PendingGroundImpact(boss->GetGUID()))
            hazards.push_back({ *spike, 5.5f });

    bool dispersed = boss->HasAura(75519); // Earthstorm
    if (dispersed)
        AddHazards(bot, hazards, 40503, 8.5f); // Quicksand
    else if (!IsTank(bot) && (IsHealer(bot) || PlayerbotAI::IsRanged(bot)))
        hazards.push_back({ boss->GetPosition(), 15.0f }); // Raging Smash can cleave two more targets.

    Tactic avoid = Avoid(bot, hazards);
    if (avoid.response == Response::Move || IsHealer(bot))
        return avoid;

    // After the scarabs die the usual assist target can still be empty.
    if (!dispersed)
        return bot->IsValidAttackTarget(boss) ? Tactic::Focus(boss) : avoid;

    std::vector<Creature*> swarm;
    bot->GetCreatureListWithEntryInGrid(swarm, 40458, 8.0f); // Jeweled Scarab
    bot->GetCreatureListWithEntryInGrid(swarm, 40450, 8.0f); // Dustbone Horror
    Player* ally = nullptr;
    uint32 nearby = 0;
    for (Creature* add : swarm)
        if (add->IsAlive() && add->IsInCombat() && bot->IsValidAttackTarget(add) && bot->GetExactDist(add) < 8.0f)
        {
            ++nearby;
            if (Unit* victim = add->GetVictim(); victim && victim != bot)
                if (Player* player = victim->ToPlayer(); player && player->GetGroup() == bot->GetGroup())
                    ally = player;
        }

    if (Tactic control = HandleSwarm(ai, nearby, ally); control.response != Response::None)
        return control;

    for (uint32 entry : { 40450, 40458 })
        if (Creature* add = FindEnemy(bot, entry, 80.0f))
            return Tactic::Focus(add);
    return avoid;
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

        // She clears the party's target at each split.
        if (bot->IsValidAttackTarget(boss))
            return Tactic::Focus(boss);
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
    // Chaos Blast hits 12 yards around its ground target. The burn
    // left behind has a smaller, 10-yard radius.
    AddHazards(bot, hazards, 41041, 13.5f);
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

    // The stairs behind Rajh lead up to a platform his chase cannot reach.
    // Dodge into the room, even if the nearer exit is up those stairs.
    static Position const center = { -318.59f, 192.86f, 343.94f };
    Tactic avoid = Avoid(bot, hazards, &center, 42.0f, 2.0f);
    if (avoid.response == Response::None && spell == 76352) // Blessing of the Sun
    {
        if (Tactic haste = PartyHaste(ai); haste.response != Response::None)
            return haste;
        if (!IsHealer(bot))
            return Tactic::Focus(boss);
    }

    return avoid;
}

Tactic ShareChargedShot(PlayerbotAI* ai, std::vector<Hazard> const& hazards)
{
    Player* bot = ai->GetBot();
    // A moving tank would turn the cleave into the stack. Let the
    // unmarked damage dealers step in without interrupting a heal.
    if (IsTank(bot) || bot->HealthBelowPct(45))
        return {};

    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
    {
        Player* ally = bot->GetMap()->GetPlayer(member.guid);
        if (!ally || !ally->IsAlive() || !bot->IsWithinDistInMap(ally, 15.0f))
            continue;

        Aura const* mark = ally->GetAura(ChargedShotWarning);
        if (!mark)
            continue;

        Creature* archer = bot->GetMap()->GetCreature(mark->GetCasterGUID());
        if (!archer || Casting(archer) != ChargedShot || !bot->IsInCombatWith(archer))
            continue;

        if (ally == bot || bot->GetExactDist(ally) <= 3.5f)
            return Tactic::Hold();

        if (IsHealer(bot) || !bot->IsWithinLOSInMap(ally) || std::abs(bot->GetPositionZ() - ally->GetPositionZ()) > 2.0f)
            continue;

        if (std::none_of(hazards.begin(), hazards.end(), [ally](Hazard const& danger)
            {
                return ally->GetExactDist2d(danger.center) < danger.radius;
            }))
            return PositionAt(bot, *ally, 3.5f);
    }

    return {};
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

    // Runecasters heal enemies within two yards of the rune. Move far
    // enough to bring a melee attacker out of it with the tank.
    if (IsTank(bot))
        if (Unit* victim = bot->GetVictim())
            if (victim->GetVictim() == bot && victim->HasAura(RuneOfHealing))
                if (Creature* rune = victim->FindNearestCreature(39258, 5.0f))
                    hazards.push_back({ rune->GetPosition(), 10.0f });

    if (Creature* lancer = FindEnemy(bot, 48141, 18.0f))
        if (lancer->HasAura(PactOfDarkness))
            hazards.push_back({ lancer->GetPosition(), 7.0f });

    Tactic avoid = Avoid(bot, hazards);
    if (avoid.response == Response::Move)
        return avoid;

    if (Tactic share = ShareChargedShot(ai, hazards); share.response != Response::None)
        return share;

    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (ally->IsAlive() && ally->HasAura(CurseOfRunecaster))
                if (Tactic cure = CastAvailable(ai, ally, { 475, 2782, 51886 }); cure.response != Response::None)
                    return cure;

    if (Creature* caster = FindEnemy(bot, 48143, 45.0f))
    {
        if (Tactic purge = DispelBossAura(ai, caster, { MoltenBarrier }, hazards); purge.response != Response::None)
            return purge;

        if (Casting(caster) == Fireball)
            if (Tactic interrupt = Interrupt(ai, caster); interrupt.response != Response::None)
                return interrupt;
    }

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
            return Earthrager(ai, boss);

    if (instance->GetBossState(Anraphet) == IN_PROGRESS)
    {
        std::vector<Hazard> hazards;
        AddHazards(bot, hazards, 41144, 7.0f); // Alpha Beams
        if (Tactic avoid = Avoid(bot, hazards); avoid.response != Response::None)
            return avoid;

        // Reacquire Anraphet after the last trogg dies or a beam
        // forces the group out of range.
        if (!IsHealer(bot))
            if (Creature* boss = instance->GetCreature(Anraphet))
                if (bot->IsInCombatWith(boss) && bot->IsValidAttackTarget(boss) && bot->IsWithinLOSInMap(boss))
                    return Tactic::Focus(boss);
        return {};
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

void AddCataclysmDungeonBotScripts()
{
    new CataclysmDungeons::PtahSpellScript();
}
