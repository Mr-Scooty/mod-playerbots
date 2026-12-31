/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "Creature.h"
#include "DynamicObject.h"
#include "GameObject.h"
#include "Group.h"
#include "InstanceScript.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"

namespace CataclysmDungeons
{
namespace
{
enum Encounters
{
    Venoxis,
    Mandokir,
    Kilnara,
    Zanzil,
    Jindo,
    Cache
};

enum Creatures
{
    VenomousEffusion = 52288,
    PoolOfAcridTears = 52197,
    Bloodvenom       = 52525,
    Ohgan            = 52157,
    PrideOfBethekk   = 52061,
    ZanziliBerserker = 52054,
    ZanziliZombie    = 52055,
    GurubashiSpirit  = 52730,
    HakkarsChains    = 52430,
    TwistedSpirit    = 52624,
    Nightmare        = 52284
};

enum Spells
{
    WhispersOfHethiss   = 96466,
    ToxicLink           = 96477,
    BreathOfHethiss     = 96509,
    DevastatingSlam     = 96740,
    FeignDeath          = 96733,
    TearsOfBlood        = 96435,
    ShadowBolt          = 96516,
    DarkSlumber         = 96446,
    GraveyardGas        = 96338,
    GasDamage           = 96335,
    VoodooBolt          = 96346,
    ToxicTorment        = 96328,
    BurningBlood        = 96326,
    FrostburnFormula    = 96325,
    Deadzone            = 97170,
    ShadowsOfHakkar     = 97172,
    SpiritWorld         = 96689,
    BrittleBarrier      = 97417,
    Pursuit             = 96631,
    EntanglingRoots     = 96633,
    ThousandBlades      = 96646,
    LightningRod        = 96698
};

enum Cauldrons
{
    Green = 208315,
    Blue  = 208314,
    Red   = 208313
};

Tactic HandleVenoxis(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    std::vector<Hazard> hazards;
    AddHazards(bot, hazards, PoolOfAcridTears, 5.0f);
    AddHazards(bot, hazards, Bloodvenom, 5.0f);
    AddHazards(bot, hazards, VenomousEffusion, 2.3f);

    if (EncounterAura(bot, ToxicLink))
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
            if (Player* ally = bot->GetMap()->GetPlayer(member.guid))
                if (ally != bot && ally->IsAlive() && EncounterAura(ally, ToxicLink))
                {
                    // Both ends may move. Move in stages when the pair starts stacked.
                    float radius = std::min(26.0f, bot->GetExactDist2d(ally) + 12.0f);
                    hazards.push_back({ ally->GetPosition(), radius });
                }

    Position const room = { -12000.5f, -1695.4f, 32.4f };
    if (Tactic move = Avoid(bot, hazards, &room, 35.0f); move.response == Response::Move)
        return move;

    if (Casting(boss) == BreathOfHethiss)
        return StepAside(bot, boss, float(M_PI) / 2.0f, 16.0f, hazards);
    if (Casting(boss) == WhispersOfHethiss)
        return Interrupt(ai, boss);
    return {};
}

Tactic Drink(Player* bot, uint32 entry)
{
    GameObject* cauldron = bot->FindNearestGameObject(entry, 80.0f);
    if (!cauldron || !cauldron->isSpawned() ||
        cauldron->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_IN_USE | GO_FLAG_NOT_SELECTABLE | GO_FLAG_LOCKED))
        return {};

    if (bot->GetGameObjectIfCanInteractWith(cauldron->GetGUID()))
        return Tactic::UseObject(cauldron);

    // Path around obstacles if the far cauldron isn't in direct sight.
    if (bot->GetExactDist2d(cauldron) > 1.5f)
        return Tactic::Dodge(cauldron->GetPosition());

    return {};
}

Tactic HandleZanzil(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    // Use the green cauldron during the warning, before the first damage tick.
    if ((Casting(boss) == GraveyardGas || EncounterAura(boss, GraveyardGas) || EncounterAura(bot, GasDamage)) &&
        !EncounterAura(bot, ToxicTorment))
        return Drink(bot, Green);

    if (Casting(boss) == VoodooBolt)
        if (Tactic interrupt = Interrupt(ai, boss); interrupt.response != Response::None)
            return interrupt;

    if (IsHealer(bot))
        return {};

    if (Creature* berserker = FindEnemy(bot, ZanziliBerserker, 70.0f))
    {
        if (!IsTank(bot) && berserker->GetHealthPct() > 65.0f && !EncounterAura(bot, FrostburnFormula))
            if (Tactic drink = Drink(bot, Blue); drink.response != Response::None)
                return drink;
        return Tactic::Focus(berserker);
    }

    if (Creature* zombie = FindEnemy(bot, ZanziliZombie, 45.0f))
    {
        if (!IsTank(bot) && !PlayerbotAI::IsRanged(bot) && !EncounterAura(bot, BurningBlood))
            if (Tactic drink = Drink(bot, Red); drink.response != Response::None)
                return drink;
        return Tactic::Focus(zombie);
    }
    return {};
}

Tactic HandleSpiritWorld(Player* bot)
{
    // Every party member needs to offer the same landing point for Body Slam.
    // Prefer a chain whose barrier is already down, then use a stable tie-break.
    std::vector<Creature*> chains;
    bot->GetCreatureListWithEntryInGrid(chains, HakkarsChains, 110.0f);
    Creature* chain = nullptr;
    for (Creature* candidate : chains)
    {
        if (!candidate->IsAlive() || !bot->IsInPhase(candidate))
            continue;
        bool shielded = candidate->HasAura(BrittleBarrier);
        if (!chain || (chain->HasAura(BrittleBarrier) && !shielded) ||
            (chain->HasAura(BrittleBarrier) == shielded && candidate->GetGUID() < chain->GetGUID()))
            chain = candidate;
    }

    if (!chain)
        return {};

    if (!chain->HasAura(BrittleBarrier))
    {
        if (!IsHealer(bot) && bot->IsValidAttackTarget(chain))
            return Tactic::Focus(chain);
        return {};
    }

    // The steps can hide a spirit that is already on its way to the party.
    // Check engagement independently of line of sight before pulling another.
    if (IsTank(bot))
    {
        std::vector<Creature*> spirits;
        bot->GetCreatureListWithEntryInGrid(spirits, GurubashiSpirit, 110.0f);
        Creature* nearest = nullptr;
        for (Creature* spirit : spirits)
        {
            if (!spirit->IsAlive() || !bot->IsInPhase(spirit))
                continue;
            if (spirit->IsEngaged())
            {
                nearest = nullptr;
                break;
            }
            if (bot->IsValidAttackTarget(spirit) && (!nearest || bot->GetDistance(spirit) < bot->GetDistance(nearest)))
                nearest = spirit;
        }

        if (nearest)
        {
            if (!bot->IsWithinLOSInMap(nearest))
                return Tactic::Move(nearest->GetPosition());
            return Tactic::Focus(nearest);
        }
    }

    if (bot->GetExactDist(chain) > 2.0f)
        return Tactic::Dodge(chain->GetPosition());

    if (!IsHealer(bot))
        if (Creature* add = FindEnemy(bot, TwistedSpirit, PlayerbotAI::IsRanged(bot) ? 25.0f : 5.0f))
            return Tactic::Focus(add);

    return Tactic::Hold();
}

Tactic HandleJindo(Player* bot, Creature* boss)
{
    if (EncounterAura(bot, SpiritWorld))
        return HandleSpiritWorld(bot);

    if (Casting(boss) == ShadowsOfHakkar || EncounterAura(boss, ShadowsOfHakkar))
        if (DynamicObject* zone = boss->GetDynObject(Deadzone))
            return TakeCover(bot, zone->GetPosition(), 3.5f);

    return {};
}

Tactic HandleCache(PlayerbotAI* ai, Creature* boss)
{
    Player* bot = ai->GetBot();
    if (Creature* nightmare = FindEnemy(bot, Nightmare, 60.0f))
        return Tactic::Focus(nightmare);

    if (Casting(boss) == LightningRod)
        return Avoid(bot, { { boss->GetPosition(), 17.0f } });
    if (Casting(boss) == ThousandBlades || boss->HasAura(ThousandBlades))
        return Avoid(bot, { { boss->GetPosition(), 14.0f } });

    if (Player* target = boss->GetVictim() ? boss->GetVictim()->ToPlayer() : nullptr)
    {
        if (target->HasAura(EntanglingRoots))
            if (Tactic dispel = DispelAlly(ai, target); dispel.response != Response::None)
                return dispel;
        if (target == bot && bot->HasAura(Pursuit))
            return Avoid(bot, { { boss->GetPosition(), 16.0f } });
    }
    return {};
}
}

Tactic ZulGurub(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    if (!instance || !bot->GetGroup())
        return {};

    for (uint32 slot = Venoxis; slot <= Cache; ++slot)
    {
        if (instance->GetBossState(slot) != IN_PROGRESS)
            continue;

        Creature* boss = instance->GetCreature(slot);
        if (!boss || !boss->IsAlive() || bot->GetExactDist2d(boss) > 125.0f)
            continue;

        switch (slot)
        {
            case Venoxis:
                return HandleVenoxis(ai, boss);
            case Mandokir:
                if (Casting(boss) == DevastatingSlam)
                    return StepAside(bot, boss, float(M_PI) / 4.0f, 65.0f);
                if (!IsTank(bot) && !IsHealer(bot))
                    if (Creature* ohgan = bot->FindNearestCreature(Ohgan, 55.0f))
                        if (!ohgan->HasAura(FeignDeath) && bot->IsValidAttackTarget(ohgan))
                            return Tactic::Focus(ohgan);
                break;
            case Kilnara:
                if (Casting(boss) == TearsOfBlood || Casting(boss) == ShadowBolt)
                    if (Tactic interrupt = Interrupt(ai, boss); interrupt.response != Response::None)
                        return interrupt;
                if (!IsHealer(bot))
                    if (Creature* panther = FindEnemy(bot, PrideOfBethekk, 40.0f))
                        if (!panther->HasAura(DarkSlumber))
                            return Tactic::Focus(panther);
                break;
            case Zanzil:
                return HandleZanzil(ai, boss);
            case Jindo:
                return HandleJindo(bot, boss);
            case Cache:
                return HandleCache(ai, boss);
        }
    }
    return {};
}
}
