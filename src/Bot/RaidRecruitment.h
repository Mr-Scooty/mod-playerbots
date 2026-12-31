/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#ifndef PLAYERBOT_RAID_RECRUITMENT_H
#define PLAYERBOT_RAID_RECRUITMENT_H

#include "ObjectGuid.h"
#include <string>
#include <unordered_map>

class LoginQueryHolder;
class Player;
class PlayerbotMgr;

namespace RaidRecruitment
{
using Loading = std::unordered_map<ObjectGuid, uint32>;
using Login = Player* (*)(PlayerbotMgr&, LoginQueryHolder const&);

std::string Start(PlayerbotMgr& mgr, std::string const& args, Loading& loading, Login login);
}

#endif
