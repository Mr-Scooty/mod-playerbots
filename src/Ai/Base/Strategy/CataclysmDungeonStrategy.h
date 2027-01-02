/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#pragma once

#include "AttackAction.h"
#include "Strategy.h"
#include <chrono>
#include <initializer_list>
#include <vector>

class CataclysmDungeonStrategy : public Strategy
{
public:
    explicit CataclysmDungeonStrategy(PlayerbotAI* ai) : Strategy(ai) {}
    std::string const getName() override { return "cataclysm dungeons"; }
    void InitTriggers(std::vector<TriggerNode*>& triggers) override;
    void InitMultipliers(std::vector<Multiplier*>& multipliers) override;
};

namespace CataclysmDungeons
{
enum class Response
{
    None,
    Move,
    Hold,
    Focus,
    SpellClick,
    VehicleCast,
    Land,
    UseObject,
    Jump,
    TurnAway,
    Cast,
    Stop,
    Gossip,
    RideWind,
    PauseDamage
};

// Trigger checks and action execution can be separated by other AI work.
// Never keep a pointer to a creature or an area effect between the two.
struct Tactic
{
    Response response = Response::None;
    Position point;
    ObjectGuid target;
    uint32 spellId = 0;
    bool interruptCast = false;
    uint8 gossipOption = 0;

    static Tactic Move(Position const& dest) { return { Response::Move, dest, {} }; }
    static Tactic Dodge(Position const& dest) { return { Response::Move, dest, {}, 0, true }; }
    static Tactic Hold() { return { Response::Hold, {}, {} }; }
    static Tactic Jump(Position const& dest) { return { Response::Jump, dest, {} }; }
    static Tactic UseObject(GameObject* object, uint32 spellId = 0);
    static Tactic TurnAway(Unit* caster);
    static Tactic Focus(Unit* target);
    static Tactic SpellClick(Creature* npc);
};

struct Hazard
{
    Position center;
    float radius;
};

bool IsTank(Player* bot);
bool IsHealer(Player* bot);
bool ShouldInterruptCast(PlayerbotAI* ai);
uint32 Casting(Unit* unit);
Aura* EncounterAura(Unit* unit, uint32 spellId);
Creature* FindEnemy(Player* bot, uint32 entry, float range);
void AddHazards(Player* bot, std::vector<Hazard>& hazards, uint32 entry, float radius);
bool ClearApproach(Position const& from, Position const& to, std::vector<Hazard> const& hazards);
Tactic Avoid(Player* bot, std::vector<Hazard> const& hazards, Position const* center = nullptr,
    float radius = 0.0f, float heightTolerance = 0.0f);
Tactic JumpInPlace(Player* bot);
Tactic StepAside(Player* bot, Creature* source, float arc, float range, std::vector<Hazard> const& hazards = {},
    float maxRadius = 40.0f);
Tactic PositionAt(Player* bot, Position const& dest, float tolerance = 1.5f);
Tactic TakeCover(Player* bot, Position const& dest, float tolerance = 1.5f);
Tactic CastAvailable(PlayerbotAI* ai, Unit* target, std::initializer_list<uint32> spells);
Tactic LaunchIceTrap(PlayerbotAI* ai, Unit* target);
Tactic HandleSwarm(PlayerbotAI* ai, uint32 nearby, Player* ally);
Tactic HealFocusedTarget(PlayerbotAI* ai, Player* tank, bool heavyDamage);
Tactic PartyHaste(PlayerbotAI* ai);
Tactic BurstDamage(PlayerbotAI* ai, Creature* boss);
Tactic DirectDamage(PlayerbotAI* ai, Creature* target);
Tactic TankCooldown(PlayerbotAI* ai, bool major);
Tactic DispelAlly(PlayerbotAI* ai, Player* target);
Tactic DispelBossAura(PlayerbotAI* ai, Creature* boss, std::initializer_list<uint32> auras,
    std::vector<Hazard> const& hazards = {});
Tactic Interrupt(PlayerbotAI* ai, Unit* caster);
bool UpdateDungeonLift(PlayerbotAI* ai);
Tactic FollowDungeonRoute(PlayerbotAI* ai);
bool UseDungeonShortcut(Player* bot, Creature* npc, uint8 option);
Tactic ThroneOfTheTides(PlayerbotAI* ai);
Tactic ShadowfangKeep(PlayerbotAI* ai);
Tactic Deadmines(PlayerbotAI* ai);
Tactic HeroicBlackrockCaverns(PlayerbotAI* ai);
Tactic GrimBatol(PlayerbotAI* ai);
Tactic HallsOfOrigination(PlayerbotAI* ai);
Tactic LostCityOfTheTolvir(PlayerbotAI* ai);
Tactic Stonecore(PlayerbotAI* ai);
Tactic VortexPinnacle(PlayerbotAI* ai);
Tactic ZulAman(PlayerbotAI* ai);
Tactic ZulGurub(PlayerbotAI* ai);
Tactic HandleMagmaw(PlayerbotAI* ai);
Tactic HandleOmnotron(PlayerbotAI* ai);
bool CheckOmnotronTargets(PlayerbotAI* ai);
bool BlockOmnotronAttack(Player* bot, Action* action);
Tactic HandleChimaeron(PlayerbotAI* ai);
bool BlockChimaeronAction(Player* bot, Action* action);
Tactic HandleAtramedes(PlayerbotAI* ai);
Tactic HandleMaloriak(PlayerbotAI* ai);
bool BlockMaloriakAction(Action* action);
Tactic HandleNefarian(PlayerbotAI* ai);
bool MoveOnBlackwingElevator(PlayerbotAI* ai, Tactic const& tactic);
bool UpdateBlackwingElevator(PlayerbotAI* ai);
bool BlockNefarianAction(Player* bot, Action* action, Tactic const& tactic);
Tactic HandleHalfus(PlayerbotAI* ai);
bool CheckHalfusInterrupt(PlayerbotAI* ai);
bool BlockHalfusAction(Action* action, Tactic const& tactic);
bool OpenWhelpCage(Player* bot, GameObject* cage);
Tactic HandleValionaTheralion(PlayerbotAI* ai);
bool BlockValionaTheralionAction(Player* bot, Action* action, Tactic const& tactic);
Tactic HandleAscendantCouncil(PlayerbotAI* ai);
bool CheckCouncilInterrupt(PlayerbotAI* ai);
bool BlockCouncilAction(Player* bot, Action* action, Tactic const& tactic);
Tactic HandleChogall(PlayerbotAI* ai);
bool CheckChogallInterrupt(PlayerbotAI* ai);
bool BlockChogallAction(Player* bot, Action* action, Tactic const& tactic);
Tactic HandleShannox(PlayerbotAI* ai);
bool BlockShannoxAction(Player* bot, Action* action, Tactic const& tactic);
Tactic HandleLordRhyolith(PlayerbotAI* ai);
bool BlockRhyolithAction(Player* bot, Action* action, Tactic const& tactic);
Tactic HandleBethtilac(PlayerbotAI* ai);
bool BlockBethtilacAction(Player* bot, Action* action, Tactic const& tactic);
bool MoveOnCinderweb(PlayerbotAI* ai, Tactic const& tactic);
Tactic HandleAlysrazor(PlayerbotAI* ai);
bool CheckAlysrazorInterrupt(PlayerbotAI* ai);
bool BlockAlysrazorAction(Player* bot, Action* action);
bool FlyWithAlysrazor(PlayerbotAI* ai, Position const& destination);
Tactic HandleFourWinds(PlayerbotAI* ai);
bool RideWind(PlayerbotAI* ai, Position const& destination);
Tactic HandleEndTime(PlayerbotAI* ai);
Tactic HandleWellOfEternity(PlayerbotAI* ai);
Tactic HandleHourOfTwilight(PlayerbotAI* ai);
bool UseTimeTransit(Player* bot, GameObject* device, uint8 option);

// Keep the same assignment through a jump, the energy drain and the
// following combat rotation. A new instance or a respawn starts a new pull.
struct ConclaveRotation
{
    enum Platform : uint8 { Entrance, West, North, East, Outside };
    enum Job : uint8 { Wing, Relief, Anchor };

    Platform home = Entrance;
    Job job = Wing;
    ObjectGuid anshal;
    uint32 instance = 0;
    bool storm = false;
};

struct ChimaeronTransition
{
    ObjectGuid boss;
    std::chrono::steady_clock::time_point deadline;
    std::chrono::steady_clock::time_point recovery;
    bool massacre = false;
    bool burn = false;
};

struct NefarianPull
{
    ObjectGuid boss;
    uint32 instance = 0;
    uint8 pillar = 3;
    uint8 electrocutes = 0;
    bool finishOnyxia = false;
    bool submerged = false;
    std::chrono::steady_clock::time_point crackle;
};

struct HalfusPull
{
    using TimePoint = std::chrono::steady_clock::time_point;
    struct Fireball
    {
        Position destination;
        TimePoint impact;
    };

    ObjectGuid boss;
    uint32 instance = 0;
    uint8 roars = 0;
    TimePoint lastRoar;
    TimePoint started;
    std::vector<Fireball> fireballs;
};

struct TwilightPull
{
    ObjectGuid valiona;
    uint32 instance = 0;
    int8 announcedLane = -1;
    ObjectGuid meteorite;
    std::chrono::steady_clock::time_point impact;
};

struct CouncilPull
{
    using TimePoint = std::chrono::steady_clock::time_point;
    ObjectGuid boss;
    uint32 instance = 0;
    TimePoint started;
    TimePoint glaciate;
    TimePoint ultimate;
    uint8 step = 0;
    bool eruption = false;
    bool winds = true;
};

struct ChogallPull
{
    ObjectGuid adherent;
    std::chrono::steady_clock::time_point fester;
};

struct ShannoxPull
{
    struct Impact
    {
        Hazard hazard;
        std::chrono::steady_clock::time_point expires;
    };

    ObjectGuid boss;
    uint32 instance = 0;
    Position center;
    float axis = 0.0f;
    std::vector<Impact> impacts;
};

struct RhyolithCall
{
    ObjectGuid foot;
    std::chrono::steady_clock::time_point next;
};

struct BethtilacPull
{
    ObjectGuid boss;
    uint32 instance = 0;
    ObjectGuid relieved;
    std::chrono::steady_clock::time_point resume;
    bool warned = false;
};

struct AlysrazorPull
{
    ObjectGuid boss;
    uint32 instance = 0;
    std::chrono::steady_clock::time_point vortex;
    Position shelter;
    ObjectGuid ring;
    bool grounded = false;
    bool landing = false;
    bool swapped = false;
};

class EncounterTrigger : public Trigger
{
public:
    explicit EncounterTrigger(PlayerbotAI* ai) : Trigger(ai, "cataclysm encounter") {}
    bool IsActive() override;
    Tactic const& GetTactic() const { return _tactic; }
    ConclaveRotation& GetConclaveRotation() { return _rotation; }
    ChimaeronTransition& GetChimaeronTransition() { return _transition; }
    NefarianPull& GetNefarianPull() { return _nefarian; }
    HalfusPull& GetHalfusPull(Creature* boss);
    TwilightPull& GetTwilightPull() { return _twilight; }
    CouncilPull& GetCouncilPull() { return _council; }
    ChogallPull& GetChogallPull() { return _chogall; }
    ShannoxPull& GetShannoxPull() { return _shannox; }
    RhyolithCall& GetRhyolithCall() { return _rhyolith; }
    BethtilacPull& GetBethtilacPull() { return _bethtilac; }
    AlysrazorPull& GetAlysrazorPull() { return _alysrazor; }
    void WarnOfGroundImpact(ObjectGuid caster, Position const& dest, Milliseconds delay);
    Position const* PendingGroundImpact(ObjectGuid caster) const;

private:
    Tactic _tactic;
    ConclaveRotation _rotation;
    ChimaeronTransition _transition;
    NefarianPull _nefarian;
    HalfusPull _halfus;
    TwilightPull _twilight;
    CouncilPull _council;
    ChogallPull _chogall;
    ShannoxPull _shannox;
    RhyolithCall _rhyolith;
    BethtilacPull _bethtilac;
    AlysrazorPull _alysrazor;
    ObjectGuid _impactCaster;
    Position _impact;
    std::chrono::steady_clock::time_point _impactTime;
};

class EncounterAction : public AttackAction
{
public:
    explicit EncounterAction(PlayerbotAI* ai) : AttackAction(ai, "handle cataclysm encounter") {}
    bool Execute(Event event) override;
};
}
