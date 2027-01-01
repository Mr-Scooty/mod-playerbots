/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "QueueOnly.h"
#include "RandomPlayerbotMgr.h"

#include "ArenaTeam.h"
#include "ArenaTeamMgr.h"
#include "Battleground.h"
#include "BattlegroundMgr.h"
#include "BattlegroundQueue.h"
#include "AiFactory.h"
#include "CharacterCache.h"
#include "DBCStores.h"
#include "Group.h"
#include "GroupMgr.h"
#include "InstanceSaveMgr.h"
#include "LfgActions.h"
#include "LFGMgr.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "PlayerbotFactory.h"
#include "Playerbots.h"
#include "RandomPlayerbotFactory.h"
#include "World.h"
#include "WorldSession.h"

#include <algorithm>
#include <array>

// Isolated queue bots cannot run back or process chat at the graveyard.
// The party's assigned dungeon can also be outside the original heroic pool.
bool QueueOnly::ReturnToDungeon(Player* bot, Player* requester)
{
    Group* group = bot->GetGroup();
    if (!bot->GetSession()->IsQueueOnlyBot() || !bot->GetPhaseShift().IsIsolated() || !group ||
        !group->isLFGGroup() || sLFGMgr->GetState(bot->GetGUID()) != lfg::LFG_STATE_DUNGEON)
        return false;

    lfg::LFGDungeonData const* dungeon = sLFGMgr->GetLFGDungeon(sLFGMgr->GetDungeon(group->GetGUID()));
    if (!dungeon || (dungeon->IsRaid() && !dungeon->IsRaidFinder()))
        return false;

    // A bot can already have been revived outside. In either case require
    // its body in the exact instance before sending it through the entrance.
    if (!bot->IsAlive() && (!bot->HasFlag(PLAYER_FLAGS, PLAYER_FLAGS_GHOST) ||
                            bot->GetCorpseLocation().GetMapId() != dungeon->map))
        return false;

    // Raid Finder binds the group. A personal raid save can belong to a regular run.
    InstanceSave* save = nullptr;
    if (dungeon->IsRaidFinder())
    {
        if (InstanceGroupBind const* bind = group->GetBoundInstance(dungeon->difficulty, dungeon->map))
            save = bind->save;
    }
    else
        save = bot->GetInstanceSave(dungeon->map, false);
    if (!save)
        return false;

    for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
    {
        Player* member = ref->GetSource();
        if (!member || (requester && member != requester) || member->GetSession()->IsBot() ||
            !member->IsInWorld() || member->IsBeingTeleported() ||
            !member->IsAlive() || member->IsInCombat() || member->GetMapId() != dungeon->map ||
            member->GetInstanceId() != save->GetInstanceId())
            continue;

        if ((!dungeon->IsRaidFinder() && !member->GetMap()->IsNonRaidDungeon()) || !member->GetMap()->GetCorpseByPlayer(bot->GetGUID()))
            return false;

        if (bot->IsBeingTeleported())
            return bot->IsBeingTeleportedFar() && bot->GetTeleportDest().GetMapId() == dungeon->map;

        return bot->IsInWorld() && bot->TeleportTo(dungeon->map, dungeon->x, dungeon->y, dungeon->z, dungeon->o);
    }
    return false;
}

namespace
{
using namespace lfg;

constexpr uint32 RandomCataclysmHeroic = 301;
constexpr uint32 SiegeOfWyrmrestTemple = 416;
constexpr uint32 FallOfDeathwing = 417;

Player* FirstHumanMember(Group* group)
{
    for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
        if (Player* member = ref->GetSource())
            if (!member->GetSession()->IsBot())
                return member;
    return nullptr;
}

// Linked players disappear on logout. The Dungeon Finder roster still contains
// their GUIDs until they leave, so keep the bots reserved for that party.
bool HasOfflineDungeonPlayer(Group const* group)
{
    if (!group->isLFGGroup())
        return false;

    for (Group::MemberSlot const& member : group->GetMemberSlots())
    {
        if (ObjectAccessor::FindConnectedPlayer(member.guid))
            continue;

        uint32 account = sCharacterCache->GetCharacterAccountIdByGuid(member.guid);
        if (account && !sPlayerbotAIConfig.IsInRandomAccountList(account))
            return true;
    }
    return false;
}

// Start with the core's expanded, lock-filtered list (including random and in-progress runs).
// Keep at least one common dungeon as each additional bot is selected.
struct DungeonRequest
{
    uint32 team;
    uint8 level;
    LfgDungeonSet dungeons;
    LfgRolesMap roles;
    uint32 randomDungeon;

    bool Full() const
    {
        return roles.size() >= sLFGMgr->GetLFGDungeon(*dungeons.begin())->GetMaxGroupSize();
    }

    bool Fits(ObjectGuid guid, uint8 role) const
    {
        LfgRolesMap party = roles;
        party[guid] = role;
        return LFGMgr::CheckGroupRoles(party, sLFGMgr->GetLFGDungeon(*dungeons.begin()));
    }

    bool CanUse(CharacterCacheEntry const& bot, uint8 botLevel) const
    {
        if (Full() || Player::TeamForRace(bot.Race) != team)
            return false;

        bool inRange = std::any_of(dungeons.begin(), dungeons.end(), [botLevel](uint32 id)
        {
            auto const* dungeon = sLFGMgr->GetLFGDungeon(id);
            return dungeon->minlevel <= botLevel && (!dungeon->maxlevel || dungeon->maxlevel >= botLevel);
        });
        if (!inRange)
            return false;

        for (uint8 role : { PLAYER_ROLE_DAMAGE, PLAYER_ROLE_HEALER, PLAYER_ROLE_TANK })
            if (sLFGMgr->CanPerformSelectedRoles(bot.Class, role) && Fits(bot.Guid, role))
                return true;
        return false;
    }

    bool Assign(Player* bot, bool queued)
    {
        if (Full() || team != bot->GetTeam())
            return false;

        ObjectGuid guid = bot->GetGUID();
        uint8 role = queued ? sLFGMgr->GetRoles(guid) : LfgJoinAction(GET_PLAYERBOT_AI(bot)).GetRoles();
        if (!Fits(guid, role))
            return false;

        LfgDungeonSet choices;
        if (queued)
        {
            // A random ticket holds the category, while its queue data holds
            // the actual maps that passed the bot's own eligibility checks.
            auto const* queue = sLFGMgr->GetQueueData(guid);
            bool queuedRandom = sLFGMgr->GetSelectedDungeons(guid).count(RandomCataclysmHeroic) != 0;
            if (!queue || queuedRandom != (randomDungeon != 0))
                return false;
            std::set_intersection(dungeons.begin(), dungeons.end(), queue->dungeons.begin(), queue->dungeons.end(),
                                  std::inserter(choices, choices.end()));
        }
        else
        {
            LfgLockMap const locks = sLFGMgr->GetLockedDungeons(guid, randomDungeon);
            for (uint32 id : dungeons)
                if (!locks.count(sLFGMgr->GetLFGDungeon(id)->Entry()))
                    choices.insert(id);
            if (!choices.empty())
            {
                // Joining the expanded list as specific heroics would save a
                // random filler to every instance it runs until the daily reset.
                LfgDungeonSet selected = randomDungeon ? LfgDungeonSet{ randomDungeon } : choices;
                sLFGMgr->JoinLfg(bot, role, selected, "");
            }
        }
        if (choices.empty() || sLFGMgr->GetState(guid) != LFG_STATE_QUEUED)
            return false;

        roles[guid] = role;
        dungeons.swap(choices);
        return true;
    }
};

struct PvpRequest
{
    BattlegroundQueueTypeId id;
    Battleground* bg;
    PvPDifficultyEntry const* bracket;
    uint8 level;
    uint8 arenaSize;
    uint32 needed[2] = {};
    bool arenaQueued = false;

    bool Matches(uint8 botLevel) const
    {
        return sDBCManager.GetBattlegroundBracketByLevel(bg->GetMapId(), botLevel) == bracket;
    }

    bool Assign(Player* bot, bool queued)
    {
        if (!Matches(bot->getLevel()))
            return false;

        if (arenaSize)
        {
            arenaQueued |= queued;
            return queued;
        }

        uint32& remaining = needed[bot->GetTeamId()];
        if (!remaining)
            return false;
        if (!queued)
            bot->GetSession()->JoinBattleground(bg->GetGUID(), 0, false);
        if (!bot->InBattlegroundQueueForBattlegroundQueueType(id))
            return false;

        --remaining;
        return true;
    }
};

using PvpQueues = std::map<std::pair<BattlegroundQueueTypeId, BattlegroundBracketId>, PvpRequest>;

void CollectRequests(Player* player, std::vector<DungeonRequest>& dungeons, PvpQueues& pvp)
{
    ObjectGuid guid = player->GetGUID();
    Group* group = player->GetGroup();
    ObjectGuid owner = group ? group->GetGUID() : guid;
    if (sPlayerbotAIConfig.randomBotJoinLfg && (!group || FirstHumanMember(group) == player) &&
        sLFGMgr->GetState(owner) == LFG_STATE_QUEUED)
    {
        if (auto const* queue = sLFGMgr->GetQueueData(owner))
        {
            LfgDungeonSet choices;
            for (uint32 id : queue->dungeons)
                if (auto const* dungeon = sLFGMgr->GetLFGDungeon(id))
                    if (dungeon->IsRaidFinder() || (!dungeon->IsRaid() && dungeon->GetMaxGroupSize() == 5))
                        choices.insert(id);
            if (!choices.empty())
            {
                uint32 randomDungeon = sLFGMgr->GetSelectedDungeons(guid).count(RandomCataclysmHeroic) ? RandomCataclysmHeroic : 0;
                dungeons.push_back({ player->GetTeam(), player->getLevel(), std::move(choices), queue->roles, randomDungeon });
            }
        }
    }

    if (!sPlayerbotAIConfig.randomBotJoinBG || player->InBattleground())
        return;

    for (uint8 slot = 0; slot < PLAYER_MAX_BATTLEGROUND_QUEUES; ++slot)
    {
        auto id = player->GetBattlegroundQueueTypeId(slot);
        if (id == BATTLEGROUND_QUEUE_NONE || player->IsInvitedForBattlegroundQueueType(id))
            continue;

        auto* bg = sBattlegroundMgr->GetBattlegroundTemplate(BattlegroundMgr::BGTemplateId(id));
        if (!bg)
            continue;

        auto* bracket = sDBCManager.GetBattlegroundBracketByLevel(bg->GetMapId(), player->getLevel());
        if (!bracket)
            continue;

        auto& request = pvp.try_emplace(std::make_pair(id, bracket->GetBracketId()),
            PvpRequest{ id, bg, bracket, player->getLevel(), BattlegroundMgr::BGArenaType(id) }).first->second;
        ++request.needed[player->GetTeamId()];
    }
}

uint8 CandidateLevel(CharacterCacheEntry const& info, uint8 target)
{
    bool dk = info.Class == CLASS_DEATH_KNIGHT;
    if (dk && sPlayerbotAIConfig.disableDeathKnightLogin)
        return 0;
    uint32 start = sWorld->getIntConfig(dk ? CONFIG_START_DEATH_KNIGHT_PLAYER_LEVEL : CONFIG_START_PLAYER_LEVEL);
    if (info.Level > start)
        return info.Level;
    if (sPlayerbotAIConfig.disableRandomLevels)
        return std::max(start, sPlayerbotAIConfig.randombotStartingLevel);
    if (target < start || target < sPlayerbotAIConfig.randomBotMinLevel || target > sPlayerbotAIConfig.randomBotMaxLevel)
        return 0;
    return target;
}

// Only count rosters that can field a full team in this bracket. Older bot
// populations can have many teams whose members span several level brackets.
template <class Available>
std::vector<ObjectGuid> SelectArenaRoster(PvpRequest const& request, std::vector<ObjectGuid> const& candidates,
                                          Available available)
{
    uint8 size = request.arenaSize;
    uint8 slot = ArenaTeam::GetSlotByType(size);
    std::array<uint32, 3> maxTeams = { sPlayerbotAIConfig.randomBotArenaTeam2v2Count,
        sPlayerbotAIConfig.randomBotArenaTeam3v3Count, sPlayerbotAIConfig.randomBotArenaTeam5v5Count };
    std::map<uint32, std::vector<ObjectGuid>> teams;
    std::map<uint32, std::vector<ObjectGuid>> unassigned;
    for (ObjectGuid guid : candidates)
    {
        auto const* info = sCharacterCache->GetCharacterCacheByGuid(guid);
        if (!info)
            continue;
        uint8 level = CandidateLevel(*info, request.level);
        if (!level || !request.Matches(level))
            continue;
        if (uint32 team = info->ArenaTeamId[slot])
            teams[team].push_back(guid);
        else if (available(guid))
            unassigned[Player::TeamForRace(info->Race)].push_back(guid);
    }

    uint32 completeTeams = 0;
    for (auto& [id, members] : teams)
    {
        ArenaTeam* team = sArenaTeamMgr->GetArenaTeamById(id);
        if (members.size() < size || !team ||
            std::find(candidates.begin(), candidates.end(), team->GetCaptain()) == candidates.end())
            continue;

        ++completeTeams;
        std::erase_if(members, [&](ObjectGuid guid) { return !available(guid); });
        if (members.size() >= size && !team->IsFighting())
            return members;
    }
    if (completeTeams < maxTeams[slot])
        for (auto const& [team, members] : unassigned)
            if (members.size() >= size)
                return members;
    return {};
}

// Rated arenas require an actual team, with a separate, temporary party for the match.
// Never recruit from player-owned teams or move a character out of its existing team.
bool QueueArena(std::vector<Player*> const& party, uint8 size)
{
    Player* leader = party.front();
    uint8 slot = ArenaTeam::GetSlotByType(size);
    if (!leader->GetArenaTeamId(slot))
    {
        auto team = std::make_unique<ArenaTeam>();
        std::string name = RandomPlayerbotFactory::CreateRandomArenaTeamName();
        if (name.empty() || !team->Create(leader->GetGUID(), size, name, 0, 0, 0, 0, 0))
            return false;
        for (Player* member : party)
            if (member != leader && !team->AddMember(member->GetGUID()))
            {
                team->Disband(nullptr);
                return false;
            }
        team->SetRatingForAll(urand(sPlayerbotAIConfig.randomBotArenaTeamMinRating,
                                    sPlayerbotAIConfig.randomBotArenaTeamMaxRating));
        team->SaveToDB();
        sArenaTeamMgr->AddArenaTeam(team.release());
    }

    Group* group = new Group();
    if (!group->Create(leader))
    {
        delete group;
        return false;
    }

    sGroupMgr->AddGroup(group);
    for (Player* member : party)
        if (member != leader && !group->AddMember(member))
        {
            group->Disband();
            return false;
        }

    leader->GetSession()->JoinRatedArena(slot);
    if (leader->InBattlegroundQueue())
        return true;
    group->Disband();
    return false;
}
}

void RandomPlayerbotMgr::UpdateQueueBots(uint32 limit)
{
    // Runs on the world thread, alongside group creation and queue processing.
    // Drop reservations whose asynchronous login failed or was cancelled.
    std::erase_if(queueLevels, [this](auto const& pending)
    {
        ObjectGuid guid = pending.first;
        if (botLoading.count(guid) || ObjectAccessor::FindConnectedPlayer(guid))
            return false;
        currentBots.remove(guid.GetCounter());
        return true;
    });

    std::vector<DungeonRequest> dungeons;
    PvpQueues pvp;
    for (Player* player : players)
        if (player && player->IsInWorld() && !player->GetSession()->IsBot())
            CollectRequests(player, dungeons, pvp);

    for (auto& [key, request] : pvp)
    {
        // Balance a single match. Don't generate another unattended battleground.
        uint32 size = std::max({ request.bg->GetMinPlayersPerTeam(), request.needed[0], request.needed[1] });
        for (uint32& count : request.needed)
            count = size - count;
    }

    time_t now = GameTime::GetGameTime();
    std::vector<Player*> idle;
    std::vector<ObjectGuid> release;
    for (auto const& [guid, bot] : playerBots)
    {
        if (!bot->GetSession()->IsQueueOnlyBot() || !bot->IsInWorld() || bot->IsBeingTeleported())
            continue;

        if (bot->InBattleground())
        {
            if (auto* bg = bot->GetBattleground())
                if (bg->GetStatus() == STATUS_WAIT_LEAVE)
                    bot->LeaveBattleground();
            continue;
        }

        if (bot->InBattlegroundQueue())
        {
            // Wait for a player to accept. A declined invitation must not send
            // two bot teams into an empty instance.
            for (uint8 slot = 0; slot < PLAYER_MAX_BATTLEGROUND_QUEUES; ++slot)
            {
                auto id = bot->GetBattlegroundQueueTypeId(slot);
                if (id == BATTLEGROUND_QUEUE_NONE)
                    continue;
                if (bot->IsInvitedForBattlegroundQueueType(id))
                {
                    GroupQueueInfo info;
                    if (sBattlegroundMgr->GetBattlegroundQueue(id).GetPlayerGroupInfoData(guid, &info))
                    {
                        uint32 instance = info.IsInvitedToBGInstanceGUID;
                        bool accepted = false;
                        bool pending = false;
                        for (Player* player : players)
                        {
                            if (!player || player->GetSession()->IsBot())
                                continue;
                            accepted |= player->GetBattlegroundId() == instance;
                            pending |= player->IsInvitedForBattlegroundInstance(instance);
                        }
                        if (accepted || !pending)
                            bot->GetSession()->RespondToBattlegroundInvite(slot, accepted);
                    }
                    break;
                }
                if (!std::any_of(pvp.begin(), pvp.end(), [bot, id](auto& entry)
                    { return entry.second.id == id && entry.second.Assign(bot, true); }))
                    bot->GetSession()->RespondToBattlegroundInvite(slot, false);
            }
            if (bot->InBattlegroundQueue() || bot->InBattleground() || bot->IsBeingTeleported())
                continue;
        }

        LfgState state = sLFGMgr->GetState(guid);
        if (state == LFG_STATE_PROPOSAL)
            continue;
        if (Group* group = bot->GetGroup())
        {
            if (FirstHumanMember(group))
            {
                if (state == LFG_STATE_ROLECHECK)
                    sLFGMgr->UpdateRoleCheck(group->GetGUID(), guid, LfgJoinAction(GET_PLAYERBOT_AI(bot)).GetRoles());
                else if (state == LFG_STATE_DUNGEON)
                    QueueOnly::ReturnToDungeon(bot);
                continue;
            }
            if (HasOfflineDungeonPlayer(group))
                continue;

            group->RemoveMember(guid);
            if (bot->IsBeingTeleported())
                continue;
        }

        if (bot->GetMap()->IsDungeon())
        {
            // A stale instance saved before this mode was enabled has no LFG return ticket.
            bot->TeleportTo(bot->m_homebindMapId, bot->m_homebindX, bot->m_homebindY, bot->m_homebindZ, 0);
            continue;
        }

        if (state == LFG_STATE_QUEUED)
        {
            if (std::any_of(dungeons.begin(), dungeons.end(), [bot](auto& d) { return d.Assign(bot, true); }))
                continue;
            sLFGMgr->LeaveLfg(guid);
        }

        if (dungeons.empty() && pvp.empty())
        {
            release.push_back(guid);
            continue;
        }
        if (auto it = queueLevels.find(guid); it != queueLevels.end())
        {
            if (it->second)
            {
                InitializeBot(bot, it->second);
                // Only equip newly generated characters. Established bots keep their
                // gear and every applicant still passes the core's item level check.
                if (bot->getLevel() == 85 && std::any_of(dungeons.begin(), dungeons.end(), [bot](DungeonRequest const& request)
                    { return request.team == bot->GetTeam() && request.dungeons.count(SiegeOfWyrmrestTemple) && !request.Full(); }))
                {
                    PlayerbotFactory factory(bot, 85, ITEM_QUALITY_EPIC);
                    factory.InitRaidMember(AiFactory::GetPlayerSpecTab(bot), 384);
                }
            }
            queueLevels.erase(it);
            if (bot->IsBeingTeleported())
                continue;
        }
        if (bot->IsAlive())
            idle.push_back(bot);
        else
            release.push_back(guid);
    }

    uint32 budget = std::min<uint32>(sPlayerbotAIConfig.randomBotsPerInterval, 5);
    auto login = [&](ObjectGuid guid, uint8 level)
    {
        if (!budget || playerBots.size() + botLoading.size() >= limit || botLoading.count(guid) ||
            ObjectAccessor::FindConnectedPlayer(guid))
            return;
        currentBots.push_back(guid.GetCounter());
        queueLevels[guid] = level;
        AddPlayerBot(guid, 0);
        queueRetry[guid] = now + 30;
        --budget;
    };

    // Reserve a full roster before logging in any arena players. Prefer an existing
    // bot team. Only create a team if the configured allowance hasn't been reached.
    for (auto& [key, request] : pvp)
    {
        uint8 size = request.arenaSize;
        if (!size || size > limit || request.arenaQueued)
            continue;

        std::vector<ObjectGuid> roster = SelectArenaRoster(request, queueCandidates, [&](ObjectGuid guid)
        {
            if (Player* online = ObjectAccessor::FindConnectedPlayer(guid))
                return std::find(idle.begin(), idle.end(), online) != idle.end();
            return botLoading.count(guid) || queueRetry[guid] <= now;
        });
        if (roster.empty())
            continue;
        std::vector<Player*> party;
        for (uint8 i = 0; i < size; ++i)
        {
            ObjectGuid guid = roster[i];
            if (Player* member = GetPlayerBot(guid))
            {
                party.push_back(member);
                std::erase(idle, member);
            }
            else if (auto const* info = sCharacterCache->GetCharacterCacheByGuid(guid))
            {
                uint8 target = CandidateLevel(*info, request.level);
                login(guid, target == info->Level ? 0 : target);
            }
        }
        if (party.size() == size && !QueueArena(party, size))
            for (Player* member : party)
                release.push_back(member->GetGUID());
    }

    for (Player* bot : idle)
    {
        if (std::any_of(dungeons.begin(), dungeons.end(), [bot](auto& d) { return d.Assign(bot, false); }))
            continue;
        if (std::any_of(pvp.begin(), pvp.end(), [bot](auto& entry) { return entry.second.Assign(bot, false); }))
            continue;
        release.push_back(bot->GetGUID());
    }

    for (ObjectGuid guid : release)
    {
        LogoutPlayerBot(guid);
        currentBots.remove(guid.GetCounter());
        queueLevels.erase(guid);
        queueRetry[guid] = now + 30;
    }

    if (dungeons.empty() && pvp.empty())
    {
        queueRetry.clear();
        return;
    }

    // Match initialized characters first. A fresh character gets its first gear
    // and spec at the requester's level without changing an established bot's level.
    for (bool fresh : { false, true })
        for (ObjectGuid guid : queueCandidates)
        {
            if (!budget || playerBots.size() + botLoading.size() >= limit)
                return;
            if (queueRetry[guid] > now || botLoading.count(guid) || ObjectAccessor::FindConnectedPlayer(guid))
                continue;

            auto const* info = sCharacterCache->GetCharacterCacheByGuid(guid);
            if (!info)
                continue;
            uint8 level = 0;
            for (DungeonRequest const& request : dungeons)
            {
                // A new character cannot have completed Siege yet.
                if (fresh && request.dungeons.size() == 1 && request.dungeons.count(FallOfDeathwing))
                    continue;
                uint8 target = CandidateLevel(*info, request.level);
                if (target && fresh == (target != info->Level) && request.CanUse(*info, target))
                {
                    level = target;
                    break;
                }
            }
            if (!level)
                for (auto const& [key, request] : pvp)
                {
                    if (request.arenaSize || !request.needed[Player::TeamForRace(info->Race) == ALLIANCE ? 0 : 1])
                        continue;
                    uint8 target = CandidateLevel(*info, request.level);
                    if (target && fresh == (target != info->Level) && request.Matches(target))
                    {
                        level = target;
                        break;
                    }
                }
            if (level)
                login(guid, fresh ? level : 0);
        }
}
