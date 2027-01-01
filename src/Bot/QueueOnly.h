/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#ifndef PLAYERBOT_QUEUE_ONLY_H
#define PLAYERBOT_QUEUE_ONLY_H

class Player;

namespace QueueOnly
{
// True when the bot is transferring back to the party's dungeon after a wipe.
bool ReturnToDungeon(Player* bot, Player* requester = nullptr);
}

#endif
