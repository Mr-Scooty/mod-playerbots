/*
 * Copyright (C) 2016+ AzerothCore <www.azerothcore.org>, released under GNU AGPL v3 license, you may redistribute it
 * and/or modify it under version 3 of the License, or (at your option), any later version.
 */

#pragma once

#include "MovementActions.h"
#include "Strategy.h"

class BlackrockCavernsStrategy : public Strategy
{
public:
    explicit BlackrockCavernsStrategy(PlayerbotAI* ai) : Strategy(ai) {}
    std::string const getName() override { return "blackrock caverns"; }
    void InitTriggers(std::vector<TriggerNode*>& triggers) override;
    void InitMultipliers(std::vector<Multiplier*>& multipliers) override;
};

class KarshArmorTrigger : public Trigger
{
public:
    explicit KarshArmorTrigger(PlayerbotAI* ai) : Trigger(ai, "karsh armor") {}
    bool IsActive() override;
};

class PositionKarshAction : public MovementAction
{
public:
    explicit PositionKarshAction(PlayerbotAI* ai) : MovementAction(ai, "position karsh") {}
    bool Execute(Event event) override;
};
