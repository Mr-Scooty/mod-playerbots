/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "MotionMaster.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellHistory.h"
#include "Vehicle.h"
#include "WorldSession.h"

namespace CataclysmDungeons
{
namespace
{
// Instance slots in grim_batol.h.
enum GrimBatolData
{
    Umbriss  = 0,
    Throngus = 1,
    Drahga   = 2,
    Erudax   = 3,
    Valiona  = 6
};

enum GrimBatolCreatures
{
    BatteredRedDrake       = 39294,
    CrimsonborneSeer       = 39405,
    TroggDweller           = 39450,
    AzureborneSeer         = 39855,
    MalignantTrogg         = 39984,
    BlitzStalker           = 40040,
    CaveIn                 = 40228,
    CrimsonborneSeer2      = 40290,
    AzureborneSeer2        = 40291,
    InvocationOfFlame      = 40355,
    FlamingSpirit          = 40357,
    SeepingTwilight        = 40365,
    GaleEye                = 40567,
    Corruptor              = 40600,
    EmpoweringFlames       = 41045,
    Fissure                = 41091,
    Net                    = 42570,
    SkardynTrogg           = 45467
};

enum GrimBatolSpells
{
    EngulfingFlames        = 74039,
    GroundSiege            = 74634,
    Blitz                  = 74670,
    BleedingWound          = 74846,
    Frenzy                 = 74853,
    ModgudsMalady          = 74837,
    PersonalPhalanx        = 74908,
    Encumbered             = 75007,
    InvocationDamage       = 75232,
    BurningShadowbolt      = 75245,
    ValionasFlame          = 75321,
    ShadowGale             = 75664,
    SiphonEssence          = 75755,
    UmbralMending          = 75763,
    FeebleBody             = 75792,
    AbsorbEarth            = 76004,
    AbsorbWater            = 76029,
    AbsorbThunder          = 76095,
    TwilightProtection     = 76303,
    TwilightShield         = 76314,
    WarpedTwilight         = 76370,
    MeatGrinder            = 76411,
    AzureBlast             = 76620,
    ConjureTwistedVisage   = 76626,
    FlameConduit           = 76766,
    FocusedGeyser          = 76797,
    Polymorph              = 76826,
    Captured               = 79377,
    BindingShadows         = 79466,
    UmbralSelfHeal         = 79467,
    FlamingFixate          = 82850,
    WaterShell             = 90522
};

Position const Roost = { -443.0f, -360.0f, 268.5f };
Position const Landing = { -452.22f, -357.59f, 267.9f };

bool BombingTarget(Creature* target)
{
    // Only the entrance run's placed troggs and Twilight packs give credit.
    // This also excludes neutral actors, summoned adds, bosses and the nets.
    switch (target->GetEntry())
    {
        case TroggDweller:
        case 39381: case 39405: case 39414: case 39415: case 39626:
        case 39854: case 39855: case 39870: case 39873: case 39890:
        case 39909: case 39954: case 39956: case 39962: case 40167:
        case 40268: case 40270: case 40272: case 40273: case 40290:
        case 40291: case 40306: case 40448: case 41073:
            return target->GetSpawnId() && target->IsAlive();
        default:
            return false;
    }
}

Tactic Bombard(PlayerbotAI* ai, Creature* drake)
{
    if (drake->GetVehicleKit()->GetPassenger(0) != ai->GetBot() || drake->GetSpellHistory()->HasCooldown(EngulfingFlames))
        return Tactic::Hold();

    Player* quester = ai->GetMaster();
    if (!quester || !quester->IsInMap(drake))
        quester = ai->GetBot();

    bool needTroggs = quester->GetReqKillOrCastCurrentCount(28852, 51182) < 30;
    bool needMinions = quester->GetReqKillOrCastCurrentCount(28852, 51184) < 15;
    std::vector<Creature*> targets;
    drake->GetCreatureListWithEntryInGrid(targets, 0, 96.0f);
    targets.erase(std::remove_if(targets.begin(), targets.end(), [drake](Creature* target)
    {
        return !BombingTarget(target) || drake->GetExactDist(target) > 96.0f || !drake->IsValidAttackTarget(target);
    }), targets.end());

    // Aim a normal vehicle cast at a cluster. Favor wounded mobs and the
    // group's unfinished objective to avoid leaving several packs half dead.
    float best = 0.0f;
    Creature* aim = nullptr;
    for (Creature* target : targets)
    {
        float score = 0.0f;
        for (Creature* nearby : targets)
            if (target->GetExactDist(nearby) < 9.8f)
            {
                float weight = nearby->GetEntry() == TroggDweller ? (needTroggs ? 1.0f : 0.2f) : (needMinions ? 1.3f : 0.2f);
                score += weight * (1.0f + (100.0f - nearby->GetHealthPct()) * 0.007f);
            }

        if (score > best && drake->IsWithinLOSInMap(target))
        {
            best = score;
            aim = target;
        }
    }

    if (!aim)
        return Tactic::Hold();

    return { Response::VehicleCast, aim->GetPosition(), drake->GetGUID(), EngulfingFlames };
}

Tactic AtRoost(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (bot->GetExactDist2d(Roost) > 55.0f)
        return {};

    // Passenger ejection leaves the last few yards of the fall to the client.
    if (bot->GetExactDist2d(Landing) < 12.0f && bot->GetPositionZ() > Landing.GetPositionZ() + 1.0f && bot->GetPositionZ() < 282.0f)
    {
        if (bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
            return Tactic::Hold();
        if (bot->HasUnitMovementFlag(MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR))
            return { Response::Land, {}, {} };
    }

    if (std::abs(bot->GetPositionZ() - Roost.GetPositionZ()) > 6.0f || ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
        return {};

    Player* leader = ai->GetMaster();
    if (!leader)
        leader = ai->GetGroupLeader();

    if (!leader || leader == bot || !leader->IsInMap(bot) || !bot->IsInPartyWith(leader) ||
        !leader->IsAlive() || leader->GetSession()->IsBot())
        return {};

    Unit* mount = leader->GetVehicleBase();
    bool flying = mount && mount->GetEntry() == BatteredRedDrake;
    if (!flying && leader->GetExactDist2d(Roost) > 50.0f)
        return {};

    // Reserve empty seats in party order so several bots don't converge on
    // the same drake. Recompute the order when another character boards.
    uint32 slot = 0;
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
    {
        if (member.guid == bot->GetGUID())
            break;

        if (Player* other = bot->GetMap()->GetPlayer(member.guid))
            if (other->IsAlive() && other->GetSession()->IsBot() && !other->GetVehicle() && other->GetExactDist(Roost) < 55.0f)
                ++slot;
    }

    std::vector<Creature*> drakes;
    bot->GetCreatureListWithEntryInGrid(drakes, BatteredRedDrake, 90.0f);
    drakes.erase(std::remove_if(drakes.begin(), drakes.end(), [](Creature* drake)
    {
        return !drake->IsAlive() || drake->HasAura(Captured) || !drake->HasFlag(UNIT_NPC_FLAGS, UNIT_NPC_FLAG_SPELLCLICK) ||
            !drake->GetVehicleKit() || !drake->GetVehicleKit()->HasEmptySeat(0);
    }), drakes.end());

    auto order = [](Creature* a, Creature* b) { return a->GetGUID() < b->GetGUID(); };
    if (flying && slot < drakes.size())
    {
        std::sort(drakes.begin(), drakes.end(), order);
        Creature* ride = drakes[slot];
        if (bot->GetNPCIfCanInteractWith(ride->GetGUID(), UNIT_NPC_FLAG_SPELLCLICK))
            return Tactic::SpellClick(ride);

        return PositionAt(bot, *ride);
    }

    // Help free the drakes only once the party has chosen to use them.
    if (flying || !drakes.empty() || (leader->GetVictim() && leader->GetVictim()->GetEntry() == Net))
    {
        std::vector<Creature*> nets;
        bot->GetCreatureListWithEntryInGrid(nets, Net, 90.0f);
        nets.erase(std::remove_if(nets.begin(), nets.end(), [bot](Creature* net)
        {
            return !net->IsAlive() || !bot->IsValidAttackTarget(net) || !bot->IsWithinLOSInMap(net);
        }), nets.end());
        if (!nets.empty())
        {
            std::sort(nets.begin(), nets.end(), order);
            Creature* net = nets[slot % nets.size()];
            float reach = PlayerbotAI::IsRanged(bot) ? 24.0f : 2.0f;
            if (bot->GetDistance(net) > reach)
                if (Tactic close = PositionAt(bot, *net); close.response == Response::Move)
                    return close;

            return Tactic::Focus(net);
        }
    }

    // With no seat available, don't try to follow an airborne leader on foot.
    return flying && !bot->IsInCombat() ? Tactic::Hold() : Tactic{};
}

// Both Skardyn and the two later bosses' adds can move past a melee
// attacker between decisions. Take short steps so a new danger or a change
// in the add's direction can be handled before the bot crosses the room.
Tactic EngageAdd(Player* bot, Creature* target)
{
    if (bot->GetVictim() == target && !bot->IsWithinMeleeRange(target) &&
        (!PlayerbotAI::IsRanged(bot) || bot->GetDistance(target) > 26.0f))
    {
        float angle = bot->GetAngle(target);
        float distance = std::min(9.0f, bot->GetExactDist2d(target) - 1.0f);
        Position next = { bot->GetPositionX() + distance * std::cos(angle),
                          bot->GetPositionY() + distance * std::sin(angle), bot->GetPositionZ() };
        if (distance > 1.0f)
            if (Tactic close = PositionAt(bot, next, 0.5f); close.response == Response::Move)
                return close;
    }

    return Tactic::Focus(target);
}

Tactic Snare(PlayerbotAI* ai, Creature* target)
{
    Player* bot = ai->GetBot();
    if (target->HasAuraType(SPELL_AURA_MOD_DECREASE_SPEED) || !bot->IsValidAttackTarget(target))
        return {};

    // Concussive Shot, Chains of Ice, Frost Shock, Slow, Curse of
    // Exhaustion, Hamstring and Wing Clip all work without stunning the add.
    return CastAvailable(ai, target, { 5116, 45524, 8056, 31589, 18223, 1715, 2974 });
}

Tactic ProtectTank(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    if (boss->GetVictim() != bot || !bot->IsWithinMeleeRange(boss))
        return {};

    // Keep an attack speed slow and physical damage reduction on the boss.
    // Do not spend rage or a global cooldown replacing an equivalent debuff.
    float distance = bot->GetExactDist(boss);
    if (!(boss->GetCreatureTemplate()->MechanicImmuneMask & (1u << (MECHANIC_SLOW_ATTACK - 1))) &&
        !boss->HasAura(6343) && !boss->HasAura(55095) && !boss->HasAura(68055) && !boss->HasAura(58180))
    {
        if (distance < 8.0f)
            if (Tactic clap = CastAvailable(ai, bot, { 6343 }); clap.response != Response::None)
                return clap;
        if (Tactic frost = CastAvailable(ai, boss, { 45477 }); frost.response != Response::None)
            return frost;
    }
    if (distance < 10.0f && !boss->HasAura(1160) && !boss->HasAura(99) && !boss->HasAura(26017) && !boss->HasAura(81130))
        if (Tactic demo = CastAvailable(ai, bot, { 1160, 99 }); demo.response != Response::None)
            return demo;

    // Prefer short cooldowns before Frenzy. Keep the major damage
    // reductions available for the faster melee swings in the last 30%.
    if (boss->HasAura(Frenzy) || bot->HealthBelowPct(35))
        return TankCooldown(ai, true);

    if (bot->HasAura(BleedingWound) || bot->HealthBelowPct(60))
        return TankCooldown(ai, false);

    return {};
}

Tactic HealTank(PlayerbotAI* ai, Creature* boss)
{
    // Blitz can change the boss target while the tank is still bleeding.
    // Ordinary healing thresholds leave a nearly full tank taking ticks.
    Player* tank = nullptr;
    for (Group::MemberSlot const& member : ai->GetBot()->GetGroup()->GetMemberSlots())
    {
        Player* ally = ai->GetBot()->GetMap()->GetPlayer(member.guid);
        if (!ally || !ally->IsAlive())
            continue;

        if (ally->HasAura(BleedingWound))
        {
            tank = ally;
            break;
        }
        if (IsTank(ally) && boss->GetVictim() == ally)
            tank = ally;
    }

    if (!tank)
        return {};

    bool bleeding = tank->HasAura(BleedingWound);
    if (tank->HealthAbovePct(90) || (!bleeding && tank->HealthAbovePct(80)))
        return {};

    Player* healer = ai->GetBot();
    if (healer->getClass() == CLASS_PALADIN && healer->GetPower(POWER_HOLY_POWER) >= 3)
        if (Tactic glory = CastAvailable(ai, tank, { 85673 }); glory.response != Response::None)
            return glory;

    if (tank->HealthBelowPct(40))
        if (Tactic quick = CastAvailable(ai, tank, { 47788, 33206, 633, 18562, 20473, 47540, 61295, 2061, 8936, 8004, 19750 });
            quick.response != Response::None)
            return quick;

    if (healer->getClass() == CLASS_DRUID && tank->HealthAbovePct(55))
        if (Tactic hot = MaintainLifebloom(ai, tank); hot.response != Response::None)
            return hot;

    if (!healer->HasAura(10060) && !healer->HasAura(80353) && !healer->HasAura(2825) && !healer->HasAura(32182))
        if (Tactic infusion = CastAvailable(ai, healer, { 10060 }); infusion.response != Response::None)
            return infusion;

    if (Tactic instant = CastAvailable(ai, tank, { 47540, 18562, 20473, 61295 }); instant.response != Response::None)
        return instant;

    if (tank->HealthAbovePct(65) && !boss->HasAura(Frenzy))
        if (Tactic small = CastAvailable(ai, tank, { 2050, 635, 331, 50464 }); small.response != Response::None)
            return small;

    return CastAvailable(ai, tank, { 2060, 82326, 77472, 5185, 2050, 635, 331, 50464 });
}

Tactic BurstDamage(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    if (bot->GetVictim() != boss || bot->HasAura(12472) || bot->HasAura(12042) ||
        bot->HasAura(3045) || bot->HasAura(13750))
        return {};

    if (bot->getClass() == CLASS_ROGUE && bot->IsWithinMeleeRange(boss) && bot->GetPower(POWER_ENERGY) < 50)
        return CastAvailable(ai, bot, { 13750 }); // Adrenaline Rush

    if (PlayerbotAI::IsRanged(bot) && bot->IsWithinDistInMap(boss, 35.0f))
        return CastAvailable(ai, bot, { 12472, 12042, 3045 }); // Icy Veins, Arcane Power, Rapid Fire

    return {};
}

bool IsControlled(Creature* trogg)
{
    return trogg->IsPolymorphed() || trogg->HasAura(51514) || trogg->HasAura(2094) ||
           trogg->HasAura(20066) || trogg->HasAura(3355) || trogg->HasAura(19386);
}

Tactic GeneralUmbriss(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    uint32 cast = Casting(boss);
    if (cast == Blitz || boss->HasUnitState(UNIT_STATE_CHARGING))
        if (Creature* target = boss->FindNearestCreature(BlitzStalker, 60.0f))
        {
            if (Tactic dodge = Avoid(bot, { { target->GetPosition(), 8.0f } }); dodge.response == Response::Move)
                return dodge;
            return Tactic::Hold();
        }

    if (cast == GroundSiege)
    {
        if (Tactic dodge = StepAside(bot, boss, float(M_PI) / 3.0f, 20.0f); dodge.response == Response::Move)
            return dodge;
        return Tactic::Hold();
    }

    // Modgud's Malady damages everyone near the dying trogg and the
    // slow can prevent the next dodge. Magic dispels remove both effects.
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (ally->IsAlive() && ally->HasAura(ModgudsMalady))
                if (Tactic dispel = DispelAlly(ai, ally); dispel.response != Response::None)
                    return dispel;

    bool healer = IsHealer(bot);
    bool tank = IsTank(bot);
    bool ranged = healer || PlayerbotAI::IsRanged(bot);
    Creature* malignant = FindEnemy(bot, MalignantTrogg, 45.0f);
    if (malignant && IsControlled(malignant))
    {
        // Pull Umbriss out of cleave range of the controlled trogg. Stay
        // on his landing so this cannot lead into the next Twilight pack.
        if (tank && boss->GetVictim() == bot && bot->GetExactDist2d(malignant) < 12.0f)
        {
            static Position const landing = { -709.0f, -443.0f, 269.0f };
            Tactic pull = Avoid(bot, { { malignant->GetPosition(), 14.0f } }, &landing, 17.0f, 1.0f);
            if (pull.response == Response::Move)
                return pull;
        }
        malignant = nullptr;
    }

    if (malignant && !tank && !healer && !malignant->HasAuraType(SPELL_AURA_PERIODIC_DAMAGE) &&
        malignant->HealthAbovePct(85))
        if (Tactic control = CastAvailable(ai, malignant, { 118, 51514, 20066, 19386, 2094 }); control.response != Response::None)
            return control;

    // Use the haste window for the approach to Frenzy and the burn itself.
    if (boss->HealthBelowPct(50))
    {
        if (Tactic haste = PartyHaste(ai); haste.response != Response::None)
            return haste;

        if (!healer && !tank)
            if (Tactic burn = BurstDamage(ai, boss); burn.response != Response::None)
                return burn;
    }

    if (healer)
        if (Tactic heal = HealTank(ai, boss); heal.response != Response::None)
            return heal;

    if (malignant && ranged && malignant->GetVictim() != bot)
        if (Tactic dodge = Avoid(bot, { { malignant->GetPosition(), 9.0f } }); dodge.response == Response::Move)
            return dodge;

    if (healer)
        return {};

    if (tank)
    {
        if (ai->GetState() != BOT_STATE_COMBAT && bot->IsValidAttackTarget(boss))
            return Tactic::Focus(boss);

        if (Tactic protect = ProtectTank(ai, boss); protect.response != Response::None)
            return protect;
    }
    else if (!boss->HasAura(Frenzy))
    {
        if (ranged && malignant)
            return EngageAdd(bot, malignant);
        if (Creature* trogg = FindEnemy(bot, SkardynTrogg, 40.0f))
            return EngageAdd(bot, trogg);
        if (malignant)
            return EngageAdd(bot, malignant);
    }

    // Do not chase the last adds through Frenzy or break crowd control.
    return bot->IsValidAttackTarget(boss) ? EngageAdd(bot, boss) : Tactic{};
}

Tactic Forgemaster(Player* bot, Creature* boss)
{
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, CaveIn, 6.5f);

    if (boss->HasAura(Encumbered) && boss->GetVictim() == bot)
    {
        // The mace triples his damage but cuts his speed. Walk him around
        // the cleared part of his patrol instead of backing into more packs.
        Player* healer = nullptr;
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
            if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
                if (ally != bot && ally->IsAlive() && IsHealer(ally) && ally->GetExactDist(bot) <= 40.0f)
                {
                    healer = ally;
                    break;
                }

        std::vector<Creature*> nearby;
        bot->GetCreatureListWithEntryInGrid(nearby, 0, 36.0f);
        for (Creature* enemy : nearby)
            if (!enemy->IsInCombat() && BombingTarget(enemy) && std::abs(enemy->GetPositionZ() - bot->GetPositionZ()) < 7.0f)
                hazards.push_back({ enemy->GetPosition(), std::min(17.0f, bot->GetExactDist2d(enemy)) });

        // On a narrow section, take a shorter step if a full retreat would
        // put the tank beyond healing range or against the wall.
        hazards.push_back({ boss->GetPosition(), 15.0f });
        for (float distance : { 15.0f, 12.0f })
        {
            hazards.back().radius = distance;
            if (Tactic kite = Avoid(bot, hazards, healer, 26.0f); kite.response == Response::Move)
                return kite;
        }
        return Tactic::Hold();
    }

    if (boss->HasAura(PersonalPhalanx) && !IsHealer(bot))
    {
        float reach = PlayerbotAI::IsRanged(bot) ? 15.0f : 8.0f;
        if (Tactic flank = StepAside(bot, boss, float(M_PI), 35.0f, hazards, reach); flank.response == Response::Move)
            return flank;
    }

    return Avoid(bot, hazards);
}

Tactic Shadowburner(PlayerbotAI* ai, Creature* boss, Creature* dragon)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, SeepingTwilight, 11.5f);
    // The stalker lingers after its five-second damaging aura expires.
    if (Creature* portal = bot->FindNearestCreature(InvocationOfFlame, 18.0f))
        if (portal->HasAura(InvocationDamage))
            hazards.push_back({ portal->GetPosition(), 5.5f });

    Creature* spirit = bot->FindNearestCreature(FlamingSpirit, 65.0f);
    bool chased = spirit && (spirit->GetVictim() == bot || bot->HasAura(FlamingFixate, spirit->GetGUID()));
    if (chased)
        hazards.push_back({ spirit->GetPosition(), 13.0f });

    bool breath = dragon && Casting(dragon) == ValionasFlame;
    if (breath)
        if (Tactic flank = StepAside(bot, dragon, float(M_PI) * 2.0f / 9.0f, 40.0f, hazards); flank.response == Response::Move)
            return flank;

    Tactic dodge = Avoid(bot, hazards);
    if (dodge.response == Response::Move)
        return dodge;
    if (spirit && !IsHealer(bot))
        if (Tactic slow = Snare(ai, spirit); slow.response != Response::None)
            return slow;

    if (chased || breath)
        return Tactic::Hold();

    // The spirit is attackable even before it chooses a victim. A fixated
    // party member must stay clear of it regardless of their assigned role.
    if (spirit && !IsHealer(bot) && !IsTank(bot) && bot->IsValidAttackTarget(spirit) && bot->IsWithinLOSInMap(spirit))
        return EngageAdd(bot, spirit);

    if (dodge.response == Response::Hold)
        return dodge;

    if (boss->HasAura(TwilightProtection) || boss->GetVehicle())
    {
        // Wait on the ledge for Valiona instead of chasing Drahga over it.
        if (!dragon || dragon->GetReactState() != REACT_AGGRESSIVE || !bot->IsValidAttackTarget(dragon))
            return Tactic::Hold();
        return IsHealer(bot) ? Tactic{} : Tactic::Focus(dragon);
    }

    if (Casting(boss) == BurningShadowbolt)
        if (Tactic stop = Interrupt(ai, boss); stop.response != Response::None)
            return stop;

    if (!IsHealer(bot) && bot->IsValidAttackTarget(boss))
        return Tactic::Focus(boss);

    return {};
}

Position const GaleCenter = { -731.1f, -828.0f, 232.5f };

Tactic ShelterFromGale(PlayerbotAI* ai, Creature* boss, Creature* eye)
{
    Player* bot = ai->GetBot();
    Position shelter = eye->GetPosition();
    bool healer = IsHealer(bot);
    bool melee = !healer && !PlayerbotAI::IsRanged(bot);

    // The channel doubles damage taken by Erudax. If he is close enough,
    // fight from his side of the five-yard eye without stepping outside.
    float reach = bot->GetMeleeRange(boss);
    float distance = eye->GetExactDist2d(boss);
    if (melee && distance > reach - 1.0f && distance < reach + 3.0f)
    {
        float angle = eye->GetAngle(boss);
        shelter.m_positionX += 3.5f * std::cos(angle);
        shelter.m_positionY += 3.5f * std::sin(angle);
    }

    Tactic cover = TakeCover(bot, shelter, 1.0f);
    if (cover.response != Response::Hold || !boss->HasAura(ShadowGale))
        return cover;

    if (Tactic haste = PartyHaste(ai); haste.response != Response::None)
        return haste;

    if (!healer && !IsTank(bot))
        if (Tactic burn = BurstDamage(ai, boss); burn.response != Response::None)
            return burn;

    if (melee && !bot->IsWithinMeleeRange(boss))
        if (Tactic shot = CastAvailable(ai, boss, { 57755, 16857, 31935, 45477, 2764, 3018 }); shot.response != Response::None)
            return shot;

    return cover;
}

Tactic DukeOfBelow(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    // The eye appears five seconds before the first pulse. Stay inside
    // the five-yard shelter through the end of the channel.
    if (Creature* eye = bot->FindNearestCreature(GaleEye, 130.0f))
        return ShelterFromGale(ai, boss, eye);

    if (Spell* cast = boss->GetCurrentSpell(CURRENT_GENERIC_SPELL))
        if (cast->GetSpellInfo()->Id == BindingShadows)
        {
            Position const* impact = cast->m_targets.GetUnitTarget();
            if (cast->m_targets.HasDst())
                impact = cast->m_targets.GetDstPos();

            // The destination locks in at launch. Let allies spread first;
            // the target then has the missile's travel time to move clear.
            if (impact && !cast->m_targets.HasDst() && cast->m_targets.GetUnitTarget() == bot)
                return Tactic::Hold();
            if (impact && bot->GetExactDist2d(impact) < 15.0f)
            {
                if (Tactic dodge = Avoid(bot, { { *impact, 10.0f } }, &GaleCenter, 50.0f); dodge.response == Response::Move)
                    return dodge;
                return Tactic::Hold();
            }
        }

    // The corruptor runs to the eggs without entering combat. Intercept
    // it in the room, slow it on the way and kick its heal if it gets there.
    if (Creature* add = bot->FindNearestCreature(Corruptor, 115.0f))
    {
        if (Casting(add) == UmbralMending)
            if (Tactic kick = Interrupt(ai, add); kick.response != Response::None)
                return kick;

        if (!Casting(add))
            if (Tactic slow = Snare(ai, add); slow.response != Response::None)
                return slow;

        if (!IsTank(bot) && !IsHealer(bot) && bot->IsValidAttackTarget(add) && bot->IsWithinLOSInMap(add))
        {
            // Both routes pass the doorway before turning towards the eggs.
            // Meet the runner there instead of chasing it up the entrance.
            if (!PlayerbotAI::IsRanged(bot) && add->GetPositionX() > -696.0f)
            {
                float y = add->GetPositionY() < -828.0f ? -833.2f : -818.6f;
                if (Tactic approach = PositionAt(bot, { -703.0f, y, 232.5f }, 2.5f); approach.response == Response::Move)
                    return approach;
            }

            return EngageAdd(bot, add);
        }
    }

    if (bot->HasAura(FeebleBody))
        return Tactic::Hold();

    if (IsTank(bot))
    {
        if (ai->GetState() != BOT_STATE_COMBAT && bot->IsValidAttackTarget(boss))
            return Tactic::Focus(boss);

        if (Tactic protect = ProtectTank(ai, boss); protect.response != Response::None)
            return protect;
    }

    if (IsHealer(bot))
        if (Tactic heal = HealTank(ai, boss); heal.response != Response::None)
            return heal;

    // Enfeebling Blow and threat changes can leave a different player
    // leading Erudax. Keep the group within a five-second run of the eye.
    float distance = bot->GetExactDist2d(GaleCenter);
    if (boss->GetVictim() == bot && distance > 8.0f)
        return PositionAt(bot, GaleCenter);

    if (IsHealer(bot))
        return distance > 14.0f ? PositionAt(bot, GaleCenter) : Tactic{};

    if (PlayerbotAI::IsRanged(bot) && distance > 16.0f && boss->GetExactDist2d(GaleCenter) < 26.0f)
        return PositionAt(bot, GaleCenter);

    return bot->IsValidAttackTarget(boss) ? EngageAdd(bot, boss) : Tactic{};
}

Tactic TwilightPacks(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    bool tank = IsTank(bot);

    // Conduit roots its target and damages allies, not the carrier.
    for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
            if (ally != bot && ally->IsAlive() && ally->HasAura(FlameConduit))
                hazards.push_back({ ally->GetPosition(), 7.5f });

    std::vector<Creature*> nearby;
    bot->GetCreatureListWithEntryInGrid(nearby, 0, 40.0f);
    Creature* seer = nullptr;
    Creature* geyser = nullptr;
    bool wait = false;
    for (Creature* enemy : nearby)
    {
        if (!enemy->IsAlive() || std::abs(enemy->GetPositionZ() - bot->GetPositionZ()) > 7.0f)
            continue;

        if (enemy->GetEntry() == Fissure)
            hazards.push_back({ enemy->GetPosition(), 4.5f });
        if (tank && enemy->GetEntry() == EmpoweringFlames)
            hazards.push_back({ enemy->GetPosition(), 10.0f });

        if (!enemy->IsInCombat() || !bot->IsValidAttackTarget(enemy) || !bot->IsWithinLOSInMap(enemy))
            continue;

        uint32 spell = Casting(enemy);
        switch (spell)
        {
            case SiphonEssence:
            case AbsorbEarth:
            case AbsorbWater:
            case AbsorbThunder:
            case TwilightShield:
            case WarpedTwilight:
            case AzureBlast:
            case ConjureTwistedVisage:
            case FocusedGeyser:
            case Polymorph:
            case UmbralSelfHeal:
            case WaterShell:
                if (Tactic stop = Interrupt(ai, enemy); stop.response != Response::None)
                    return stop;
                break;
            default:
                break;
        }

        if (spell == FocusedGeyser)
            geyser = enemy;
        if (spell == AzureBlast || enemy->HasAura(MeatGrinder))
        {
            hazards.push_back({ enemy->GetPosition(), spell == AzureBlast ? 10.0f : 7.0f });
            if (enemy == bot->GetVictim())
                wait = true;
        }

        switch (enemy->GetEntry())
        {
            case CrimsonborneSeer:
            case CrimsonborneSeer2:
            case AzureborneSeer:
            case AzureborneSeer2:
                if (!seer || enemy->GetHealthPct() < seer->GetHealthPct())
                    seer = enemy;
                break;
            default:
                break;
        }
    }

    if (geyser)
        if (Tactic sidestep = StepAside(bot, geyser, float(M_PI) / 6.0f, 25.0f, hazards); sidestep.response == Response::Move)
            return sidestep;

    if (Tactic dodge = Avoid(bot, hazards); dodge.response != Response::None)
        return dodge;

    if (seer && !tank && !IsHealer(bot))
        return Tactic::Focus(seer);

    return wait ? Tactic::Hold() : Tactic{};
}
}

Tactic GrimBatol(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    if (Creature* drake = bot->GetVehicleCreatureBase())
        return drake->GetEntry() == BatteredRedDrake ? Bombard(ai, drake) : Tactic::Hold();

    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance)
        return {};

    if (instance->GetBossState(Umbriss) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Umbriss))
            return GeneralUmbriss(ai, boss);

    if (instance->GetBossState(Throngus) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Throngus))
            return Forgemaster(bot, boss);

    if (instance->GetBossState(Drahga) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Drahga))
            return Shadowburner(ai, boss, instance->GetCreature(Valiona));

    if (instance->GetBossState(Erudax) == IN_PROGRESS)
        if (Creature* boss = instance->GetCreature(Erudax))
            return DukeOfBelow(ai, boss);

    if (Tactic ride = AtRoost(ai); ride.response != Response::None)
        return ride;

    return bot->IsInCombat() ? TwilightPacks(ai) : Tactic{};
}
}
