/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "CataclysmDungeonStrategy.h"

#include "AiObjectContext.h"
#include "AllSpellScript.h"
#include "Creature.h"
#include "GameObject.h"
#include "GameTime.h"
#include "GenericSpellActions.h"
#include "Group.h"
#include "InstanceScript.h"
#include "LastMovementValue.h"
#include "LFG.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MovementTypedefs.h"
#include "Pet.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "Transport.h"
#include "WorldSession.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <list>
#include <vector>

namespace CataclysmDungeons
{
namespace
{
enum Encounter : uint32
{
    Nefarian          = 5,
    Elevator          = 31,
    Onyxia            = 33,
    BoneWarrior       = 41918,
    Prototype         = 41948,
    Flashpoint        = 42595,
    Shadowblaze       = 42596,
    DischargeWarning  = 78090,
    Discharge         = 77832,
    Charge            = 78949,
    Breath            = 77826,
    FeignDeath        = 70628,
    Empower           = 79330,
    BlastNova         = 80734,
    Brushfire         = 94630
};

constexpr float Pi = float(M_PI);
constexpr float FloorOffset = -0.49f;
constexpr float PillarHeight = 9.925f;
constexpr float DeckRadius = 48.0f;

// Offsets from the elevator, in the same order as the prototypes'
// jump destinations. The elevator faces pi radians and moves vertically.
Position const Pillars[] =
{
    { 40.50549f, -0.06254f, PillarHeight },
    { -20.47418f, -34.21686f, PillarHeight },
    { -20.44454f, 34.39596f, PillarHeight }
};

Position Deck(GameObject* lift, float x = 0.0f, float y = 0.0f)
{
    return { lift->GetPositionX() + x, lift->GetPositionY() + y, lift->GetPositionZ() + FloorOffset };
}

Position Pillar(GameObject* lift, uint8 pillar, float inward = 0.0f)
{
    Position pos = Pillars[pillar];
    float scale = 1.0f - inward / 40.0f;
    pos.m_positionX *= scale;
    pos.m_positionY *= scale;
    lift->ToTransportBase()->CalculatePassengerPosition(pos.m_positionX, pos.m_positionY, pos.m_positionZ);
    return pos;
}

Tactic Approach(Player* bot, Position const& dest, float tolerance = 1.5f)
{
    if (bot->GetExactDist2d(dest) <= tolerance && std::abs(bot->GetPositionZ() - dest.GetPositionZ()) < 0.7f)
        return Tactic::Hold();
    return Tactic::Dodge(dest);
}

bool OnDeck(Player* bot, GameObject* lift)
{
    return bot->GetExactDist2d(lift) <= DeckRadius + 1.0f &&
        std::abs(bot->GetPositionZ() - lift->GetPositionZ() - FloorOffset) < 1.25f;
}
}

// Static transports are absent from the map's moving-boat scan. Supply
// the passenger offset a client normally reports when stepping aboard.
bool UpdateBlackwingElevator(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* raid = bot->GetInstanceScript();
    if (!raid || raid->GetBossState(Nefarian) != IN_PROGRESS || !bot->GetGroup() || !bot->GetGroup()->isRaidGroup())
        return false;

    GameObject* lift = raid->GetGameObject(Elevator);
    if (!lift || !lift->ToTransportBase())
        return false;

    TransportBase* transport = lift->ToTransportBase();
    if (bot->GetTransport())
        return bot->GetTransport() == transport;

    if (!bot->IsAlive() || bot->IsBeingTeleported() || bot->GetVehicle() || !OnDeck(bot, lift) ||
        bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE ||
        ai->HasStrategy("stay", ai->GetState()))
        return false;

    bot->GetMotionMaster()->Clear();
    bot->StopMoving();
    Position& offset = bot->m_movementInfo.transport.pos;
    offset.Relocate(bot);
    float orientation = offset.GetOrientation();
    transport->CalculatePassengerOffset(offset.m_positionX, offset.m_positionY, offset.m_positionZ, &orientation);
    offset.SetOrientation(orientation);
    transport->AddPassenger(bot);
    return bot->GetTransport() == transport;
}

bool MoveOnBlackwingElevator(PlayerbotAI* ai, Tactic const& tactic)
{
    Player* bot = ai->GetBot();
    GameObject* lift = bot->GetInstanceScript()->GetGameObject(Elevator);
    if (!lift || !ai->CanMove() || ai->HasStrategy("stay", ai->GetState()) ||
        bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return false;

    if (bot->IsNonMeleeSpellCast(false))
        ai->InterruptSpell();

    Position const& dest = tactic.point;
    if (!bot->GetTransport() && OnDeck(bot, lift))
        UpdateBlackwingElevator(ai);

    bot->GetMotionMaster()->Clear();
    bot->StopMoving();
    LastMovement& last = ai->GetAiObjectContext()->GetValue<LastMovement&>("last movement")->Get();
    last.clear();
    if (bot->GetExactDist(dest) < 0.1f)
        return true;

    float dz = dest.GetPositionZ() - bot->GetPositionZ();
    if (tactic.response == Response::Jump)
    {
        // The balcony drop, the last step out of the lava and the
        // return to the floor all use server-driven jump splines.
        if (dz > 1.3f || dz < -60.0f || bot->GetExactDist2d(dest) > 23.0f)
            return false;
        constexpr float speed = 7.5f;
        float time = (speed + std::sqrt(speed * speed - 2.0f * Movement::gravity * dz)) / Movement::gravity;
        bot->GetMotionMaster()->MoveJumpWithGravity(dest, bot->GetExactDist(dest) / time, Movement::gravity);
    }
    else
    {
        // The static navmesh sees the lava under the deck. MovePoint
        // transforms the world destination into a passenger spline.
        last.Set(bot->GetMapId(), dest.GetPositionX(), dest.GetPositionY(), dest.GetPositionZ(),
            0.0f, 0.0f, MovementPriority::MOVEMENT_FORCED);
        bot->GetMotionMaster()->MovePoint(0, dest, false, dz > 2.0f ? bot->GetSpeed(MOVE_SWIM) : 0.0f);
    }
    return true;
}

namespace
{
bool CanKick(Player* player)
{
    for (uint32 id : { 6552, 1766, 47528, 96231, 57994, 2139, 34490, 80964, 80965 })
        if (player->HasSpell(id))
            return true;
    return false;
}

struct Raid
{
    Player* main = nullptr;
    Player* off = nullptr;
    Player* kiter = nullptr;
    uint32 healer = 0;
    std::vector<Player*> alive;
    bool protectedRaid = false;
    bool channeling = false;

    Raid(Player* bot, GameObject* lift)
    {
        Player* runner = nullptr;
        unsigned best = 0, healers = 0;
        alive.reserve(bot->GetGroup()->GetMembersCount());
        for (Group::MemberSlot const& member : bot->GetGroup()->GetMemberSlots())
        {
            Player* player = bot->GetMap()->GetPlayer(member.guid);
            if (!player || !player->IsAlive() || player->GetExactDist2d(lift) > 100.0f)
                continue;
            alive.push_back(player);
            if (member.roles & lfg::PLAYER_ROLE_TANK)
            {
                if (!main)
                    main = player;
                else if (member.flags & MEMBER_FLAG_MAINTANK)
                {
                    kiter = off;
                    off = main;
                    main = player;
                }
                else if (!off)
                    off = player;
                else if (!kiter)
                    kiter = player;
            }
            else if (member.roles & lfg::PLAYER_ROLE_HEALER)
            {
                if (player == bot)
                    healer = healers;
                if (player->GetSession()->IsBot())
                    ++healers;
                channeling |= Casting(player) == 740 || Casting(player) == 64843;
            }
            else if (player->GetSession()->IsBot() && (member.roles & lfg::PLAYER_ROLE_DAMAGE))
            {
                // The raid builder fields two tanks. Prefer a hunter or
                // frost control while both tanks have a dragon to handle.
                unsigned score = player->getClass() == CLASS_HUNTER ? 5 :
                    player->getClass() == CLASS_MAGE ? 4 : player->getClass() == CLASS_DEATH_KNIGHT ? 3 :
                    PlayerbotAI::IsRanged(player, true) ? 2 : 1;
                if (score > best)
                {
                    best = score;
                    runner = player;
                }
            }
            protectedRaid |= player->HasAura(81782) || player->HasAura(98007) ||
                player->HasAura(70940) || player->HasAura(97463);
        }
        if (!kiter)
            kiter = runner;
    }

    // Place the human on the far pillar. Assign healers and reliable
    // interrupts first, then balance total numbers. Freeze on takeoff
    // so deaths cannot send survivors swimming between pillars.
    uint8 AssignPillar(Player* bot) const
    {
        struct Team { unsigned size = 0, heals = 0, kicks = 0; };
        std::array<Team, 3> teams{};
        for (int pass = 0; pass < 4; ++pass)
            for (Player* player : alive)
            {
                bool healer = IsHealer(player);
                bool kick = player->GetSession()->IsBot() && CanKick(player);
                int order = !player->GetSession()->IsBot() ? 0 : healer ? 1 : kick ? 2 : 3;
                if (pass != order)
                    continue;

                auto best = std::min_element(teams.begin(), teams.end(), [&](Team const& a, Team const& b)
                {
                    if (healer && a.heals != b.heals)
                        return a.heals < b.heals;
                    if (kick && a.kicks != b.kicks)
                        return a.kicks < b.kicks;
                    return a.size < b.size;
                });
                if (player == bot)
                    return uint8(best - teams.begin());
                ++best->size;
                best->heals += healer;
                best->kicks += kick;
            }
        return 0;
    }
};

Tactic Heal(PlayerbotAI* ai, Raid const& raid, Player* assignment, bool danger)
{
    Player* bot = ai->GetBot();
    Player* patient = nullptr;
    unsigned injured = 0;
    for (Player* player : raid.alive)
    {
        if (!bot->IsWithinDistInMap(player, 39.0f) || !bot->IsWithinLOSInMap(player))
            continue;

        injured += player->HealthBelowPct(70);
        if (player->HealthBelowPct(danger ? 97 : 85) && (!patient || player->GetHealthPct() < patient->GetHealthPct()))
            patient = player;
    }

    if (assignment && assignment->HealthBelowPct(danger ? 95 : 75) && (!patient || patient->HealthAbovePct(40)) &&
        bot->IsWithinDistInMap(assignment, 39.0f) && bot->IsWithinLOSInMap(assignment))
        patient = assignment;

    if (!patient)
        return Tactic::Hold();
    if (injured >= 4 && !raid.channeling && patient->HealthAbovePct(30))
        if (Tactic channel = CastAvailable(ai, bot, { 740, 64843 }); channel.response == Response::Cast)
            return channel;
    if (injured >= 3 && patient->HealthAbovePct(40))
    {
        if (Tactic heal = CastAvailable(ai, patient, { 34861, 48438, 1064, 82327 }); heal.response == Response::Cast)
            return heal;
        if (ai->CanCastSpell(73920, patient->GetPositionX(), patient->GetPositionY(), patient->GetPositionZ()))
            return { Response::Cast, patient->GetPosition(), {}, 73920 };
    }
    if (Tactic heal = HealFocusedTarget(ai, patient, danger || IsTank(patient)); heal.response == Response::Cast)
        return heal;
    return Tactic::Hold();
}

Tactic SurviveCrackle(PlayerbotAI* ai, Raid const& raid, NefarianPull const& pull)
{
    Player* bot = ai->GetBot();
    // The machine fires five seconds after the threshold is crossed.
    // Give shorter effects time to last through the hit.
    if (GameTime::GetGameTimeSteadyPoint() + std::chrono::seconds(4) < pull.crackle)
        return {};

    if (!raid.protectedRaid)
    {
        if (ai->CanCastSpell(62618, bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ()))
            return { Response::Cast, bot->GetPosition(), {}, 62618 };
        if (Tactic save = CastAvailable(ai, bot, { 70940, 98008, 97462 }); save.response == Response::Cast)
            return save;
    }
    if (IsTank(bot))
        return TankCooldown(ai, true);
    if (bot->HealthBelowPct(85))
        return CastAvailable(ai, bot, { 48707, 498, 22812, 47585, 11426, 31224, 19263 });
    return {};
}

Tactic PillarPhase(PlayerbotAI* ai, GameObject* lift, Raid const& raid, NefarianPull& pull)
{
    Player* bot = ai->GetBot();
    if (pull.pillar >= 3)
        pull.pillar = raid.AssignPillar(bot);

    Position top = Pillar(lift, pull.pillar, 1.3f);
    Position edge = Pillar(lift, pull.pillar, 6.5f);
    float height = bot->GetPositionZ() - lift->GetPositionZ();
    if (lift->GetGoState() == GO_STATE_TRANSPORT_ACTIVE)
        pull.submerged = true;

    // Leave the pillar once the floor has cleared the lava. Shadow
    // of Cowardice punishes players still up here on the landing.
    if (pull.submerged && lift->GetGoState() != GO_STATE_TRANSPORT_ACTIVE)
    {
        if (lift->GetPositionZ() < 3.0f)
            return IsHealer(bot) ? Heal(ai, raid, nullptr, false) : Tactic::Hold();
        if (height > 2.0f)
        {
            Position floor = Pillar(lift, pull.pillar, 14.0f);
            floor.m_positionZ = Deck(lift).GetPositionZ();
            return Tactic::Jump(floor);
        }
        return Approach(bot, Deck(lift, bot == raid.main ? -12.0f : 0.0f, bot == raid.main ? 0.0f : 12.0f));
    }

    if (height < PillarHeight - 0.45f)
    {
        // Run to the base before the floor sinks, swim up alongside
        // the pillar, then jump the last yard over its lip.
        if (lift->GetPositionZ() > 1.0f)
            edge.m_positionZ = Deck(lift).GetPositionZ();
        else
            edge.m_positionZ -= 1.0f;
        if (Tactic move = Approach(bot, edge, 0.7f); move.response == Response::Move)
            return move;
        if (height >= PillarHeight - 1.3f)
            return Tactic::Jump(top);
        return IsHealer(bot) ? Heal(ai, raid, nullptr, false) : Tactic::Hold();
    }

    if (Tactic move = Approach(bot, top, 2.0f); move.response == Response::Move)
        return move;

    // Each team interrupts its own prototype. Once the first available
    // kick lands the cast ends, leaving the others ready for the next.
    Creature* target = bot->FindNearestCreature(Prototype, 12.0f, true);
    if (target && Casting(target) == BlastNova)
        if (Tactic kick = Interrupt(ai, target); kick.response == Response::Cast)
            return kick;

    if (IsHealer(bot))
        return Heal(ai, raid, nullptr, true);
    return target && bot->IsValidAttackTarget(target) ? Tactic::Focus(target) : Tactic::Hold();
}

Position Radial(Position const& center, float angle, float radius)
{
    return { center.GetPositionX() + std::cos(angle) * radius, center.GetPositionY() + std::sin(angle) * radius,
        center.GetPositionZ() };
}

bool Safe(Position const& pos, std::vector<Hazard> const& hazards)
{
    return std::none_of(hazards.begin(), hazards.end(), [&](Hazard const& hazard)
    {
        return pos.GetExactDist2d(hazard.center) < hazard.radius;
    });
}

// Stay on the flat disc. The normal terrain height lookup returns the
// floor underneath the transport, even directly beside the dragons.
Position SafeSpot(Position const& here, Position preferred, Position const& center, std::vector<Hazard> const& hazards)
{
    if (preferred.GetExactDist2d(center) > DeckRadius)
        preferred = Radial(center, center.GetAngle(preferred), DeckRadius);

    bool hereSafe = Safe(here, hazards);
    bool goalSafe = Safe(preferred, hazards);
    if (goalSafe && (hazards.empty() || !hereSafe || ClearApproach(here, preferred, hazards)))
        return preferred;

    Position best = here;
    float cost = 1000.0f;
    for (float distance : { 6.0f, 12.0f, 18.0f })
        for (unsigned i = 0; i < 12; ++i)
        {
            Position option = Radial(here, float(i) * Pi / 6, distance);
            option.m_positionZ = center.GetPositionZ();
            if (option.GetExactDist2d(center) > DeckRadius || !Safe(option, hazards))
                continue;
            float score = option.GetExactDist2d(preferred) + distance * 0.25f;
            if (hereSafe && !ClearApproach(here, option, hazards))
                score += 40.0f;
            // Favour a detour that clears the whole pillar in one turn.
            if (goalSafe && !ClearApproach(option, preferred, hazards))
                score += 8.0f;
            if (score < cost)
            {
                cost = score;
                best = option;
            }
        }
    return best;
}

// A dragon can stop alongside a pillar after being picked up from
// the balcony side. Keep the raid on the same side of the obstruction.
Position Wing(Creature* dragon, float angle, Position const& center, std::vector<Hazard> const& hazards)
{
    for (float adjust : { 0.0f, Pi / 8, -Pi / 8 })
        for (float radius : { 12.0f, 8.0f, 4.0f })
        {
            Position pos = Radial(*dragon, angle + adjust, radius);
            pos.m_positionZ = center.GetPositionZ();
            if (pos.GetExactDist2d(center) < DeckRadius && Safe(pos, hazards) &&
                dragon->IsWithinLOS(pos.GetPositionX(), pos.GetPositionY(), pos.GetPositionZ() + 1.5f))
                return pos;
        }
    return Radial(*dragon, angle, 6.0f);
}

Tactic Kite(PlayerbotAI* ai, GameObject* lift, bool final, std::vector<Hazard> const& hazards)
{
    Player* bot = ai->GetBot();
    std::list<Creature*> bones;
    bot->GetCreatureListWithEntryInGrid(bones, BoneWarrior, 105.0f);
    Creature* loose = nullptr;
    Creature* nearest = nullptr;
    unsigned close = 0;
    for (Creature* bone : bones)
    {
        if (!bone->IsAlive() || bone->HasAura(FeignDeath) || !bot->IsValidAttackTarget(bone))
            continue;
        if (!nearest || bot->GetExactDist2d(bone) < bot->GetExactDist2d(nearest))
            nearest = bone;
        if (bone->GetVictim() != bot && (bot->getClass() != CLASS_HUNTER || bot->GetDistance(bone) >= 5.0f) &&
            (!loose || bot->GetExactDist2d(bone) < bot->GetExactDist2d(loose)))
            loose = bone;
        close += bot->GetExactDist2d(bone) < 9.0f;
    }
    if (!nearest)
        return {};

    if (loose && bot->IsWithinLOSInMap(loose))
        if (Tactic taunt = CastAvailable(ai, loose, { 355, 6795, 62124, 56222, 20736 }); taunt.response == Response::Cast)
            return taunt;

    if (close)
    {
        if (bot->HealthBelowPct(55))
            if (Tactic save = TankCooldown(ai, true); save.response == Response::Cast)
                return save;

        if (Tactic stun = CastAvailable(ai, bot, { 2812, 46968, 122 }); stun.response == Response::Cast)
            return stun;
        if (close >= 2 && loose)
            if (Tactic area = CastAvailable(ai, bot, { 6343, 77758, 48721, 26573, 1449 }); area.response == Response::Cast)
                return area;
    }

    if (loose && !close && bot->IsWithinLOSInMap(loose) &&
        (bot->getClass() != CLASS_HUNTER || bot->GetWeaponForAttack(RANGED_ATTACK, true)))
        if (Tactic tag = CastAvailable(ai, loose, { 2643, 3044, 5116, 2136, 30455, 45477, 47541, 57755, 31935, 20271, 16857 });
            tag.response == Response::Cast)
            return tag;

    if (!Safe(*bot, hazards) || bot->GetMotionMaster()->GetCurrentMovementGeneratorType() != POINT_MOTION_TYPE)
    {
        Position center = Deck(lift);
        // Keep the bones together away from both breaths in phase
        // one. In phase three lead the pack ahead of the spreading fire.
        float angle = center.GetAngle(bot);
        Position dest;
        if (final)
            dest = Radial(center, angle + Pi / 5.0f, 34.0f);
        else
        {
            float side = bot->GetPositionY() > center.GetPositionY() ? -1.0f : 1.0f;
            dest = Deck(lift, -28.0f, side * 16.0f);
        }

        if (close || !Safe(*bot, hazards) || bot->GetExactDist2d(center) < 22.0f ||
            nearest->GetAuraCount(Empower) >= 2 || (final && bot->GetExactDist2d(nearest) < 16.0f))
            return Approach(bot, SafeSpot(*bot, dest, center, hazards));
    }
    if (loose && bot->IsWithinMeleeRange(loose) && bot->IsWithinLOSInMap(loose))
        return Tactic::Focus(loose);
    return Tactic::Hold();
}

Tactic ControlBones(PlayerbotAI* ai, Player* kiter)
{
    if (!kiter || kiter == ai->GetBot() || kiter->GetExactDist2d(ai->GetBot()) > 32.0f)
        return {};

    Creature* bone = kiter->FindNearestCreature(BoneWarrior, 7.0f, true);
    if (bone && bone->GetVictim() == kiter && !bone->HasAura(FeignDeath) &&
        bone->GetAuraCount(Empower) >= 2 && !bone->HasUnitState(UNIT_STATE_STUNNED | UNIT_STATE_ROOT))
        return CastAvailable(ai, bone, { 853, 5116, 45524, 339, 19386 });
    return {};
}

Tactic TankDragon(PlayerbotAI* ai, GameObject* lift, Creature* dragon, bool onyxia, bool final,
    bool discharge, bool hold, std::vector<Hazard> const& hazards, Player* kiter = nullptr)
{
    Player* bot = ai->GetBot();
    if (dragon->GetVictim() != bot)
        if (Tactic taunt = CastAvailable(ai, dragon, { 355, 6795, 62124, 56222 }); taunt.response == Response::Cast)
            return taunt;

    Position center = Deck(lift);
    // The dragons have 18 and 20 yards of combat reach. Pull to the
    // rim on opposite sides to separate their centres by over 50 yards.
    Position anchor = Deck(lift, -8.0f, onyxia ? -47.0f : 47.0f);
    if (final)
    {
        // Turn the head away from the kiter before the pack crosses
        // the breath. Keep the same side until they clear the centre.
        float x = kiter ? kiter->GetPositionX() - center.GetPositionX() : 30.0f;
        bool faceEntrance = x < -10.0f || (x < 10.0f && bot->GetPositionX() > center.GetPositionX());
        anchor = Deck(lift, faceEntrance ? 10.0f : -10.0f, 0.0f);
    }
    else if (onyxia && discharge)
    {
        // Turn her a quarter turn away from the players on the wing.
        anchor = Radial(*dragon, Pi, 11.0f);
        anchor.m_positionZ = center.GetPositionZ();
    }

    if (dragon->GetVictim() != bot && !bot->IsWithinMeleeRange(dragon))
        anchor = dragon->GetPosition();
    if (Tactic move = Approach(bot, SafeSpot(*bot, anchor, center, hazards)); move.response == Response::Move)
        return move;

    if (Casting(dragon) == Breath || bot->HealthBelowPct(50))
        if (Tactic save = TankCooldown(ai, bot->HealthBelowPct(50)); save.response == Response::Cast)
            return save;
    if (hold && dragon->GetVictim() == bot)
        return { Response::PauseDamage, {}, {}, 0, true };
    return Tactic::Focus(dragon);
}

Tactic EnterArena(Player* bot, GameObject* lift)
{
    // Follow the player's drop from the Orb of Culmination. The
    // balcony, the outer ledge and the raised deck are distinct floors.
    if (bot->GetPositionZ() > 50.0f)
    {
        Position lip = { -33.0f, -224.6f, 63.25f };
        if (bot->GetExactDist2d(lip) > 42.0f)
            return {};
        if (bot->GetExactDist2d(lip) > 1.0f)
            return Tactic::Dodge(lip);
        return Tactic::Jump({ -52.0f, -224.6f, 8.47f });
    }

    if (bot->GetExactDist2d(lift) > DeckRadius + 1.0f && bot->GetExactDist2d(lift) < 72.0f &&
        std::abs(bot->GetPositionZ() - 8.47f) < 2.0f)
        return Tactic::Dodge(Radial(Deck(lift), lift->GetAngle(bot), 40.0f));

    if (OnDeck(bot, lift))
        return Tactic::Dodge(bot->GetPosition());
    return {};
}
}

bool BlockNefarianAction(Player* bot, Action* action, Tactic const& tactic)
{
    auto* cast = dynamic_cast<CastSpellAction*>(action);
    if (!cast)
        return false;

    std::string const spell = cast->getSpell();
    if (spell == "rallying cry" || spell == "divine guardian" || spell == "spirit link totem" ||
        spell == "power word: barrier" || spell == "divine hymn" || spell == "tranquility")
        return true;

    // Do not let an assist or a generic AoE rotation attack the flying
    // dragon, wake a controlled bone warrior or trigger a third crackle.
    if (tactic.response == Response::Hold && !IsHealer(bot))
        return true;
    if (tactic.response == Response::Focus && !IsHealer(bot))
        if (Unit* target = cast->GetTarget())
            if (target->IsCreature() && target->GetGUID() != tactic.target && bot->IsHostileTo(target))
                return true;
    return false;
}

Tactic HandleNefarian(PlayerbotAI* ai)
{
    Player* bot = ai->GetBot();
    InstanceScript* instance = bot->GetInstanceScript();
    Group* group = bot->GetGroup();
    if (!instance || !group || !group->isRaidGroup() || !group->GetLfgRoles(bot->GetGUID()) ||
        bot->GetVehicle() || ai->HasStrategy("stay", ai->GetState()))
        return {};

    Creature* boss = instance->GetCreature(Nefarian);
    GameObject* lift = instance->GetGameObject(Elevator);
    if (!boss || !boss->IsAlive() || !lift || !lift->ToTransportBase() || bot->GetExactDist2d(lift) > 116.0f)
        return {};
    if (bot->GetMotionMaster()->GetCurrentMovementGeneratorType() == EFFECT_MOTION_TYPE)
        return Tactic::Hold();
    if (instance->GetBossState(Nefarian) != IN_PROGRESS)
    {
        Player* leader = ai->GetMaster();
        if (!leader || !leader->IsAlive() || leader->GetMap() != bot->GetMap() ||
            leader->GetExactDist2d(lift) > 100.0f || bot->IsInCombat())
            return {};
        if (leader->GetPositionZ() >= 59.0f)
        {
            Position lip = { -33.0f, -224.6f, 63.25f };
            if (bot->GetPositionZ() < 59.0f || bot->GetExactDist2d(lip) > 20.0f)
                return {};
            return Approach(bot, lip, 0.8f);
        }
        if (OnDeck(bot, lift))
            return Tactic::Hold();
    }
    if (!bot->GetTransport())
        return EnterArena(bot, lift);
    if (bot->GetTransport() != lift->ToTransportBase())
        return {};

    auto* trigger = dynamic_cast<EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter"));
    if (!trigger)
        return {};
    NefarianPull& pull = trigger->GetNefarianPull();
    if (pull.boss != boss->GetGUID() || pull.instance != bot->GetInstanceId())
    {
        pull = {};
        pull.boss = boss->GetGUID();
        pull.instance = bot->GetInstanceId();
    }

    Raid raid(bot, lift);
    Creature* ony = instance->GetCreature(Onyxia);
    bool final = boss->HasAura(Brushfire) || ((!ony || !ony->IsAlive()) && boss->GetReactState() == REACT_AGGRESSIVE &&
        pull.submerged && !boss->HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY));
    if (!final && (!ony || !ony->IsAlive()))
    {
        Spell* shot = bot->GetCurrentSpell(CURRENT_AUTOREPEAT_SPELL);
        if (bot->GetVictim() == boss || (shot && shot->m_targets.GetUnitTargetGUID() == boss->GetGUID()) ||
            (bot->GetPet() && bot->GetPet()->GetVictim() == boss))
            return { Response::PauseDamage, {}, {}, 0, true };
        return PillarPhase(ai, lift, raid, pull);
    }

    auto now = GameTime::GetGameTimeSteadyPoint();
    while (pull.electrocutes < 9 && boss->GetHealth() <= boss->CountPctFromMaxHealth(90 - pull.electrocutes * 10))
    {
        ++pull.electrocutes;
        pull.crackle = now + std::chrono::milliseconds(5300);
    }

    bool crackle = now < pull.crackle;
    bool landed = final || (boss->GetReactState() == REACT_AGGRESSIVE && !boss->HasUnitMovementFlag(MOVEMENTFLAG_DISABLE_GRAVITY));
    bool discharge = !final && (ony->HasAura(DischargeWarning) || ony->HasAura(Discharge));
    bool burnNefarian = final;
    if (!final && landed)
    {
        // This build adds 17 charges per Electrocute. Budget for one
        // already in flight and leave time to finish Onyxia at 30%.
        unsigned charge = ony->GetAuraCount(Charge) + (now + std::chrono::milliseconds(500) < pull.crackle ? 17u : 0u);
        if (boss->GetHealthPct() <= 73.0f || charge >= 85 ||
            (charge >= 68 && ony->HealthAbovePct(15)) || (charge >= 60 && pull.electrocutes < 2))
            pull.finishOnyxia = true;
        burnNefarian = !pull.finishOnyxia && ony->GetHealthPct() <= 30.0f;
    }

    if (!final && pull.finishOnyxia && bot != raid.main && bot->GetVictim() == boss)
        return { Response::PauseDamage, {}, {}, 0, true };

    std::vector<Hazard> hazards;
    if (Position const* impact = trigger->PendingGroundImpact(boss->GetGUID()))
        hazards.push_back({ *impact, final ? 8.0f : 11.0f });
    for (uint8 pillar = 0; pillar < 3; ++pillar)
        hazards.push_back({ Pillar(lift, pillar), 7.0f });
    if (final)
    {
        AddHazards(bot, hazards, Flashpoint, 7.0f);
        AddHazards(bot, hazards, Shadowblaze, 6.0f);
    }

    Position center = Deck(lift);
    if (!Safe(*bot, hazards))
        return Approach(bot, SafeSpot(*bot, *bot, center, hazards), 0.7f);
    if (crackle)
        if (Tactic save = SurviveCrackle(ai, raid, pull); save.response == Response::Cast)
            return save;

    Player* kiter = final && raid.off ? raid.off : raid.kiter;
    if (bot == raid.main)
    {
        if (!landed)
            return Approach(bot, Deck(lift, 0.0f, 17.0f));
        return TankDragon(ai, lift, boss, false, final, false, !final && pull.finishOnyxia, hazards, kiter);
    }
    if (!final && bot == raid.off)
        return TankDragon(ai, lift, ony, true, false, discharge, burnNefarian, hazards);

    if (bot == kiter)
    {
        if (Tactic kite = Kite(ai, lift, final, hazards); kite.response != Response::None)
            return kite;
        if (final && bot == raid.off)
            return Approach(bot, Deck(lift, 25.0f, 0.0f));
    }

    Creature* target = burnNefarian ? boss : ony;
    Player* assignment = nullptr;
    Position spot;
    if (final)
    {
        // Stack on a wing and change sides if fire reaches the group.
        float angle = boss->GetOrientation() + (std::cos(boss->GetOrientation()) > 0.0f ? Pi / 2 : -Pi / 2);
        spot = Wing(boss, angle, center, hazards);
        if (!Safe(spot, hazards))
            spot = Wing(boss, angle + Pi, center, hazards);
        if (IsHealer(bot))
            assignment = raid.healer % 2 == 0 ? raid.main : kiter;
    }
    else if (IsHealer(bot))
    {
        unsigned lane = raid.healer % 3;
        assignment = lane == 0 ? raid.off : lane == 1 ? raid.main : kiter;
        if (!discharge)
            spot = Deck(lift, lane == 2 ? -10.0f : 10.0f, lane == 0 ? -16.0f : lane == 1 ? 16.0f : 0.0f);
        else if (lane == 1)
            spot = Deck(lift, 5.0f, 36.0f); // Beyond the 60-yard discharge, in range of Nefarian's tank.
        else
        {
            float tail = raid.off && raid.off->GetSession()->IsBot() ? 0.0f : ony->GetOrientation() + Pi;
            spot = Wing(ony, tail, center, hazards);
        }
    }
    else
    {
        // The off-tank turns Onyxia's tail toward this wing during
        // Discharge. With a human tank use her actual facing instead.
        float angle = target->GetOrientation();
        if (discharge && target == ony)
            angle = raid.off && raid.off->GetSession()->IsBot() ? 0.0f : angle + Pi;
        else
            angle += std::sin(angle) < 0.0f ? Pi / 2 : -Pi / 2;
        spot = Wing(target, angle, center, hazards);
    }

    spot.m_positionZ = center.GetPositionZ();
    float tolerance = bot->IsWithinLOSInMap(target) ? 2.5f : 0.5f;
    if (Tactic move = Approach(bot, SafeSpot(*bot, spot, center, hazards), tolerance); move.response == Response::Move)
        return move;
    if (final)
        if (Tactic haste = PartyHaste(ai); haste.response == Response::Cast)
            return haste;

    if (IsHealer(bot))
        return Heal(ai, raid, assignment, crackle || discharge);

    if (!final && !landed && ony->GetHealthPct() <= 30.0f)
        return { Response::PauseDamage, {}, {}, 0, true };
    if (Tactic control = ControlBones(ai, kiter); control.response == Response::Cast)
        return control;
    if (final)
        if (Tactic burst = BurstDamage(ai, boss); burst.response == Response::Cast)
            return burst;
    return Tactic::Focus(target);
}
}

// The missiles have a destination before there is an add or fire at
// the impact point. Let each bot react to the telegraph during flight.
class NefarianBotSpells : public AllSpellScript
{
public:
    NefarianBotSpells() : AllSpellScript("playerbots_nefarian") { }

    void OnSpellCast(Spell* spell, WorldObject* caster, SpellInfo const* info, bool /*skipCheck*/) override
    {
        if ((info->Id != 78682 && info->Id != 81031) || caster->GetEntry() != 41376 ||
            caster->GetMapId() != 669 || caster->GetMap()->IsHeroic() || !spell->m_targets.HasDst())
            return;

        std::vector<Player*> players;
        caster->GetPlayerListInGrid(players, 180.0f);
        for (Player* player : players)
            if (PlayerbotAI* ai = GET_PLAYERBOT_AI(player))
                if (auto* trigger = dynamic_cast<CataclysmDungeons::EncounterTrigger*>(ai->GetAiObjectContext()->GetTrigger("cataclysm encounter")))
                    trigger->WarnOfGroundImpact(caster->GetGUID(), *spell->m_targets.GetDstPos(), Milliseconds(spell->GetDelayMoment() + 500));
    }
};

void AddNefarianBotScripts()
{
    new NefarianBotSpells();
}
