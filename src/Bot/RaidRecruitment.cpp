/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#include "RaidRecruitment.h"

#include "CharacterCache.h"
#include "Chat.h"
#include "Group.h"
#include "GroupMgr.h"
#include "LFGMgr.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotFactory.h"
#include "PlayerbotGuildMgr.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"
#include "World.h"
#include "WorldSession.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <memory>
#include <sstream>

namespace RaidRecruitment
{
namespace
{
using namespace lfg;

constexpr uint8 RaidLevel = 85;
constexpr char Usage[] = "Use .playerbots raid <t11|t12|t13> <n|h> <main-tank|off-tank|dps|heals> <10|25>";

struct Options
{
    uint8 size;
    uint8 role;
    bool mainTank;
    Difficulty difficulty;
    uint16 itemLevel;

    bool Parse(std::string args)
    {
        std::transform(args.begin(), args.end(), args.begin(), [](unsigned char c) { return std::tolower(c); });
        std::istringstream input(args);
        std::string tier, mode, job, count, extra;
        if (!(input >> tier >> mode >> job >> count) || input >> extra)
            return false;

        bool heroic = mode == "h" || mode == "heroic";
        if (!heroic && mode != "n" && mode != "normal")
            return false;

        if (tier == "t11")
            itemLevel = heroic ? 372 : 359;
        else if (tier == "t12")
            itemLevel = heroic ? 391 : 378;
        else if (tier == "t13")
            itemLevel = heroic ? 410 : 397;
        else
            return false;

        if (count == "10" || count == "10-man")
        {
            size = 10;
            difficulty = heroic ? RAID_DIFFICULTY_10MAN_HEROIC : RAID_DIFFICULTY_10MAN_NORMAL;
        }
        else if (count == "25" || count == "25-man")
        {
            size = 25;
            difficulty = heroic ? RAID_DIFFICULTY_25MAN_HEROIC : RAID_DIFFICULTY_25MAN_NORMAL;
        }
        else
            return false;

        mainTank = job == "main-tank" || job == "mt" || job == "tank";
        if (mainTank || job == "off-tank" || job == "ot")
            role = PLAYER_ROLE_TANK;
        else if (job == "heals" || job == "healer" || job == "heal")
            role = PLAYER_ROLE_HEALER;
        else if (job == "dps")
            role = PLAYER_ROLE_DAMAGE;
        else
            return false;

        return true;
    }
};

struct Spec
{
    uint8 cls;
    uint8 tab;
};

constexpr Spec Tanks[] = {
    { CLASS_PALADIN, PALADIN_TAB_PROTECTION }, { CLASS_WARRIOR, WARRIOR_TAB_PROTECTION },
    { CLASS_DEATH_KNIGHT, DEATH_KNIGHT_TAB_BLOOD }
};
constexpr Spec Healers[] = {
    { CLASS_PRIEST, PRIEST_TAB_DISCIPLINE }, { CLASS_SHAMAN, SHAMAN_TAB_RESTORATION },
    { CLASS_DRUID, DRUID_TAB_RESTORATION }, { CLASS_PALADIN, PALADIN_TAB_HOLY },
    { CLASS_PRIEST, PRIEST_TAB_HOLY }
};
constexpr Spec Damage[] = {
    { CLASS_MAGE, MAGE_TAB_FIRE }, { CLASS_HUNTER, HUNTER_TAB_MARKSMANSHIP }, { CLASS_ROGUE, ROGUE_TAB_COMBAT },
    { CLASS_WARLOCK, WARLOCK_TAB_DESTRUCTION }, { CLASS_DEATH_KNIGHT, DEATH_KNIGHT_TAB_UNHOLY },
    { CLASS_WARRIOR, WARRIOR_TAB_ARMS }, { CLASS_PRIEST, PRIEST_TAB_SHADOW }, { CLASS_DRUID, DRUID_TAB_BALANCE },
    { CLASS_SHAMAN, SHAMAN_TAB_ELEMENTAL }, { CLASS_PALADIN, PALADIN_TAB_RETRIBUTION }
};

struct Recruit
{
    ObjectGuid guid;
    Spec spec;
    uint8 role;
};

bool CanAssemble(Player* leader)
{
    return leader->IsInWorld() && leader->IsAlive() && !leader->IsInCombat() && !leader->IsBeingTeleported() &&
           !leader->GetGroup() && !leader->GetGroupInvite() && !leader->GetMap()->Instanceable() &&
           !leader->InBattlegroundQueue() && sLFGMgr->GetState(leader->GetGUID()) == LFG_STATE_NONE &&
           !leader->GetSession()->isLogingOut() && leader->getLevel() == RaidLevel;
}

// Reserve the entire roster in the same table used by addclass and queue
// logins. Only one asynchronous character load is outstanding per leader.
class Request : public std::enable_shared_from_this<Request>
{
public:
    Request(Player* leader, Options options, Loading& loading, Login login)
        : _leader(leader->GetGUID()), _account(leader->GetSession()->GetAccountId()), _options(options),
          _loading(loading), _login(login) { }

    bool Plan(Player* leader)
    {
        std::array<std::vector<ObjectGuid>, MAX_CLASSES> available;
        std::array<uint8, MAX_CLASSES> counts{};
        ++counts[leader->getClass()];
        for (uint8 cls = CLASS_WARRIOR; cls <= CLASS_DRUID; ++cls)
        {
            uint8 key = RandomPlayerbotMgr::GetTeamClassIdx(leader->GetTeamId() == TEAM_ALLIANCE, cls);
            auto const& pool = sRandomPlayerbotMgr.addclassCache;
            auto it = pool.find(key);
            if (it == pool.end())
                continue;

            for (ObjectGuid guid : it->second)
            {
                auto const* info = sCharacterCache->GetCharacterCacheByGuid(guid);
                if (!info || !info->AccountId || info->Class != cls || Player::TeamForRace(info->Race) != leader->GetTeam() ||
                    _loading.count(guid) || ObjectAccessor::FindConnectedPlayer(guid) ||
                    (info->GuildId && PlayerbotGuildMgr::instance().IsRealGuild(info->GuildId)))
                    continue;
                available[cls].push_back(guid);
            }
        }

        // Claim scarce roles first. Prefer an unrepresented class, counting
        // the human, then cycle through the available melee and ranged specs.
        auto fill = [&](uint8 role, uint8 count, auto const& specs)
        {
            if (_options.role == role)
                --count;
            for (uint8 i = 0; i < count; ++i)
            {
                Spec const* best = nullptr;
                for (size_t j = 0; j < std::size(specs); ++j)
                {
                    Spec const& spec = specs[(i + j) % std::size(specs)];
                    if (!available[spec.cls].empty() && (!best || counts[spec.cls] < counts[best->cls]))
                        best = &spec;
                }
                if (!best)
                    return false;

                auto& bots = available[best->cls];
                _members.push_back({ bots.back(), *best, role });
                bots.pop_back();
                ++counts[best->cls];
            }
            return true;
        };

        uint8 healers = _options.size == 10 ? 3 : 6;
        return fill(PLAYER_ROLE_TANK, 2, Tanks) && fill(PLAYER_ROLE_HEALER, healers, Healers) &&
               fill(PLAYER_ROLE_DAMAGE, _options.size - healers - 2, Damage);
    }

    bool Begin()
    {
        for (Recruit const& member : _members)
            _loading.emplace(member.guid, _account);
        if (Next())
            return true;
        Release();
        return false;
    }

private:
    void Release()
    {
        for (size_t i = _ready; i < _members.size(); ++i)
            _loading.erase(_members[i].guid);
    }

    bool Next()
    {
        ObjectGuid guid = _members[_ready].guid;
        auto holder = std::make_shared<LoginQueryHolder>(sCharacterCache->GetCharacterAccountIdByGuid(guid), guid);
        if (!holder->Initialize())
            return false;

        sWorld->AddQueryHolderCallback(CharacterDatabase.DelayQueryHolder(holder)).AfterComplete(
            [request = shared_from_this()](SQLQueryHolderBase const& result)
            {
                request->Loaded(static_cast<LoginQueryHolder const&>(result));
            });
        return true;
    }

    void Cancel(PlayerbotMgr& mgr, char const* message)
    {
        Release();
        for (size_t i = 0; i < _ready; ++i)
            mgr.LogoutPlayerBot(_members[i].guid);
        ChatHandler(mgr.GetMaster()->GetSession()).SendSysMessage(message);
    }

    void Loaded(LoginQueryHolder const& holder)
    {
        // The account may now be playing a different character. The regular
        // logout hook owns any already attached bots in that case.
        WorldSession* session = sWorld->FindSession(_account);
        Player* leader = session ? session->GetPlayer() : nullptr;
        PlayerbotMgr* mgr = leader && leader->GetGUID() == _leader ? GET_PLAYERBOT_MGR(leader) : nullptr;
        if (!mgr)
        {
            Release();
            return;
        }

        if (!CanAssemble(leader) || mgr->GetPlayerbotsCount() != _ready)
            return Cancel(*mgr, "Raid cancelled. Remain solo and out of combat until the raid is ready.");

        Recruit const& member = _members[_ready];
        if (holder.GetPreparedResult(PLAYER_LOGIN_QUERY_LOAD_GROUP) || ObjectAccessor::FindConnectedPlayer(member.guid))
            return Cancel(*mgr, "Raid cancelled. A selected bot is already in use.");

        Player* bot = _login(*mgr, holder);
        if (!bot)
            return Cancel(*mgr, "Raid cancelled. A bot could not log in.");

        _loading.erase(member.guid);
        ++_ready;
        PlayerbotAI* ai = GET_PLAYERBOT_AI(bot);
        if (!ai || bot->GetGroup() || !bot->IsInWorld() || bot->getClass() != member.spec.cls ||
            bot->GetTeam() != leader->GetTeam() || !sRandomPlayerbotMgr.IsAddclassBot(bot))
            return Cancel(*mgr, "Raid cancelled. A bot was unavailable.");

        ai->SetNextCheckDelay(60000);
        PlayerbotFactory factory(bot, RaidLevel, ITEM_QUALITY_EPIC);
        if (!factory.InitRaidMember(member.spec.tab, _options.itemLevel))
            return Cancel(*mgr, "Raid cancelled. A bot could not be equipped or specialized.");

        if (_ready == _members.size())
            Assemble(*mgr);
        else if (!Next())
            Cancel(*mgr, "Raid cancelled. A bot could not be loaded.");
    }

    void Assemble(PlayerbotMgr& mgr)
    {
        Player* leader = mgr.GetMaster();
        for (Recruit const& member : _members)
        {
            Player* bot = mgr.GetPlayerBot(member.guid);
            if (!bot || !bot->IsInWorld() || bot->GetGroup() || !GET_PLAYERBOT_AI(bot))
                return Cancel(mgr, "Raid cancelled. A bot left during setup.");
        }

        auto raid = std::make_unique<Group>();
        if (!raid->Create(leader))
            return Cancel(mgr, "Could not create a raid group.");

        Group* group = raid.release();
        sGroupMgr->AddGroup(group);
        group->ConvertToRaid();
        group->SetRaidDifficulty(_options.difficulty);
        group->SetLfgRoles(_leader, _options.role);
        for (Recruit const& member : _members)
        {
            Player* bot = mgr.GetPlayerBot(member.guid);
            if (!group->AddMember(bot))
            {
                group->Disband();
                return Cancel(mgr, "Raid cancelled. A bot could not join the group.");
            }
            group->SetLfgRoles(member.guid, member.role);
        }
        // Tanks are selected first. With an off-tank player the first bot
        // is the main tank, exactly as when the player heals or deals damage.
        group->SetGroupMemberFlag(_options.mainTank ? _leader : _members.front().guid, true, MEMBER_FLAG_MAINTANK);
        for (Recruit const& member : _members)
        {
            PlayerbotAI* ai = GET_PLAYERBOT_AI(mgr.GetPlayerBot(member.guid));
            ai->ResetStrategies(false);
            ai->SetNextCheckDelay(100);
        }
        ChatHandler(leader->GetSession()).PSendSysMessage(
            "%u-player raid ready. Travel to your raid and say 'summon' in raid chat.", _options.size);
    }

    ObjectGuid _leader;
    uint32 _account;
    Options _options;
    Loading& _loading;
    Login _login;
    std::vector<Recruit> _members;
    size_t _ready = 0;
};
}

std::string Start(PlayerbotMgr& mgr, std::string const& args, Loading& loading, Login login)
{
    Options options;
    if (!options.Parse(args))
        return Usage;

    Player* leader = mgr.GetMaster();
    if (!leader->CanBeGameMaster() && (!sPlayerbotAIConfig.addClassCommand || sPlayerbotAIConfig.autoInitOnly))
        return "Raid setup requires addclass and permission to initialize bot gear.";
    if (options.size - 1 > sPlayerbotAIConfig.maxAddedBots)
        return "This raid would exceed AiPlayerbot.MaxAddedBots.";
    if (!CanAssemble(leader))
        return "Start solo at level 85, alive, outside instances, out of combat and out of queues.";
    if (std::any_of(loading.begin(), loading.end(), [leader](auto const& entry)
        { return entry.second == leader->GetSession()->GetAccountId(); }))
        return "Bots are already loading. Wait for them to finish.";
    if (mgr.GetPlayerbotsCount())
        return "Remove your existing bots before creating a raid.";

    auto request = std::make_shared<Request>(leader, options, loading, login);
    if (!request->Plan(leader))
        return "Not enough available addclass bots for the requested roles and faction.";
    if (!request->Begin())
        return "Unable to start loading raid bots.";
    return "Preparing " + std::to_string(options.size - 1) + " bots with item level up to " +
           std::to_string(options.itemLevel) + ". Wait for the raid ready message.";
}
}
