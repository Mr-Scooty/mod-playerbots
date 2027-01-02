## TODO: Update for ShatterCore

<p align="center">
    <a href="https://github.com/mod-playerbots/mod-playerbots/blob/master/README.md">English</a>
    |
    <a href="https://github.com/mod-playerbots/mod-playerbots/blob/master/README_CN.md">中文</a>
    |
    <a href="https://github.com/mod-playerbots/mod-playerbots/blob/master/README_ES.md">Español</a>
</p>


<div align="center">
  <img src="banner.png" alt="Playerbots Banner" width="700px">
</div>

<div align="center">
    <img src="https://github.com/mod-playerbots/mod-playerbots/actions/workflows/macos_build.yml/badge.svg">
    <img src="https://github.com/mod-playerbots/mod-playerbots/actions/workflows/core_build.yml/badge.svg">
    <img src="https://github.com/mod-playerbots/mod-playerbots/actions/workflows/windows_build.yml/badge.svg">
</div>

# Playerbots Module
`mod-playerbots` is an [AzerothCore](https://www.azerothcore.org/) module that adds player-like bots to a server. The project is based off [IKE3's Playerbots](https://github.com/ike3/mangosbot).

Features include:

- The ability to log in alt characters as bots, allowing players to interact with their other characters, form parties, level up, and more
- Random bots that wander through the world, complete quests, and otherwise behave like players, simulating the MMO experience
- Bots capable of running most raids and battlegrounds
- Highly configurable settings to define how bots behave
- Excellent performance, even when running thousands of bots

We also have a **[Discord server](https://discord.gg/NQm5QShwf9)** where you can discuss the project, ask questions, and get involved in the community!

## Queue-only random bots on ShatterCore

Build ShatterCore's `playerbots` branch together with this module's `port-4.3.4` branch. Edit the existing settings in `etc/modules/playerbots.conf`, add the new option and restart the worldserver.

```ini
AiPlayerbot.Enabled = 1
AiPlayerbot.RandomBotAutologin = 1
AiPlayerbot.RandomBotQueueOnly = 1
AiPlayerbot.RandomBotJoinLfg = 1
AiPlayerbot.RandomBotJoinBG = 1
AiPlayerbot.RandomBotAutoJoinBG = 0
```

Keep automatic login enabled so the server can bring characters online on demand. Set either `RandomBotJoinLfg` or `RandomBotJoinBG` to 0 to disable that queue type. Set `RandomBotQueueOnly` back to 0 to restore the usual world population. The default is 0.

- The server logs in random characters when a player queues. Waiting bots are hidden outdoors and do not roam or join world chat. Manually added characters and `.bot addclass` companions work as usual.
- Dungeon Finder fills vacancies in five-player groups using the party's eligible dungeons and the bots' actual specializations. Normal dungeon locks apply.
- Disconnecting or logging out during a dungeon keeps your place in the party. The bots follow another player in the group or wait for someone to reconnect. They count toward `MaxRandomBots` while waiting. Choose **Leave Party** when you're done.
- Battlegrounds use the player's level bracket and the battleground's team minimum. Rated arenas require a full player party with a valid arena team. Bots supply an opposing team. The server can create a persistent team from unassigned random characters if the configured team count allows it.
- `MaxRandomBots` caps concurrent random bots. Keep it high enough to provide the required factions, levels and roles. Existing characters keep their levels. New characters can be initialized at a queued player's level within the configured limits. A queue can still wait if the pool lacks eligible bots.
- Cancelling the last queue releases waiting bots. Dungeon bots remain with their group until the last player leaves. PvP bots leave when the match ends. World population targets and autonomous battleground starts are inactive in this mode.

## Cataclysm raid groups on ShatterCore

Start solo at level 85, outside instances and queues, with no other bots loaded.

```text
.playerbots raid <t11|t12|t13> <n|h> <main-tank|off-tank|dps|heals> <10|25>
```

For example, `.playerbots raid t12 h heals 25` makes you the raid leader and one of six healers. After the ready message, travel to the entrance yourself and type `/raid summon`. The command skips automatic summons even when `AiPlayerbot.SummonWhenGroup` is enabled. Use `.playerbots bot remove *` to dismiss the bots.

| Raid size including you | Tanks | Healers | DPS |
| --- | --- | --- | --- |
| 10 | 2 | 3 | 5 |
| 25 | 2 | 6 | 17 |

Choose the role **you** will play. The group marks the main tank and sets raid difficulty. Your talents and equipment stay unchanged. You can also use `mt`, `ot`, `healer`, `10-man`, `25-man`, `normal` and `heroic`.

| Tier | Normal bot item level cap | Heroic bot item level cap |
| --- | --- | --- |
| T11 | 359 | 372 |
| T12 | 378 | 391 |
| T13 | 397 | 410 |

Tier limits equipment and leaves the choice of raid to you. The command rebuilds the selected addclass bots' talents and equipped items for this run. Existing instance lockouts still apply. The server needs enough available same-faction addclass characters and `AiPlayerbot.MaxAddedBots` of at least 9 or 24. Regular players need `AiPlayerbot.AddClassCommand` enabled and `AiPlayerbot.AutoInitOnly` disabled. Queue-only mode is supported.

### Conclave of Wind on normal difficulty

Use `.playerbots raid t11 n dps 10` or choose your own role and size. Summon at the entrance, take a jet stream to your starting platform and wait for the bots to split up before pulling. Your starting platform and raid role determine which spot the bots leave for you.

* **DPS** start west with Anshal and the Creepers or east with Rohash. Join Nezir in the north at 72 of 90 energy and return when the jet streams reopen after Sleet Storm.
* **Tanks** start west or north. At 72 energy, trade platforms with the other tank and stay there until the next swap. On Anshal, pull the boss and his adds clear of Soothing Breeze.
* **Healers** on west and north cover the outgoing tank, then cross before the streams close. A healer starting east stays with Rohash through Hurricane.

Bots use the jet streams themselves. Keep the `stay` strategy off for this encounter.

### Al'Akir on normal difficulty

After the Conclave, take a slipstream to the center and let the bots spread out before pulling. Keep `stay` off. The same strategy runs automatically for 10 and 25 players with `AiPlayerbot.ApplyInstanceStrategies` enabled.

* **100–80%** Find a small group near a healer. The main tank stays in melee. Ranged players stand on the outer ring and run in during Wind Burst. Watch the gaps in Squall Line and avoid the ice trails.
* **80–25%** Group up near the main tank. The off-tank pulls Stormlings away from the group and DPS kill them promptly to maintain Feedback. Save Bloodlust, Heroism or Time Warp for the third stack.
* **Below 25%** Fly with the bots on the west side near Al'Akir's head. Follow them down one level, dive near the bottom, then climb in steps as Lightning Clouds appear. With Lightning Rod, move at least 20 yards sideways at the group's altitude until the effect ends.

The timing follows the encounter's casts, auras and cloud spawns. See the [Wowhead Al'Akir strategy guide](https://www.wowhead.com/cata/guide/raids/throne-of-the-four-winds/alakir-strategy) for the mechanics.

### Magmaw on normal difficulty

Use `.playerbots raid t11 n dps 10` or choose your own role and raid size. In Blackwing Descent, clear the Drakonid Chainwielder on the approach and both Drakonid Drudges by the ledge first. Bring the group to the ledge with `/raid summon` and keep `stay` off. The strategy starts on pull with `AiPlayerbot.ApplyInstanceStrategies` enabled.

* **Tanks** engage first and stay in melee on the right as you face Magmaw. Take over when the other tank has Sweltering Armor.
* **Healers and melee** group on the left. Keep healing the tank during Mangle. Move out of the steaming side before Massive Crash.
* **Ranged DPS** stay with the ranged bots. Move together when Pillar of Flame appears, slow the parasites and burn them down. Move away from the group if infected.
* **Hooks and burst** are automatic. Two bots take the pincers and hook the spike. If you board first, fire your hook when the second rider is seated. Switch to the exposed head and use damage cooldowns while it is vulnerable.

See the [Wowhead Magmaw strategy guide](https://www.wowhead.com/cata/guide/raids/blackwing-descent/magmaw-strategy) for the encounter mechanics.

### Omnotron Defense System on normal difficulty

Use `.playerbots raid t11 n dps 10` or choose another role and size. Clear the two Golem Sentries, summon the raid inside the room with `/raid summon` and keep `stay` off. With `AiPlayerbot.ApplyInstanceStrategies` enabled, the bots react when you pull the first active golem.

* **Tanks** hold the first golem and pick up the next one with the free tank. Move your golem out of Power Generators and separate it before a shield or Poison Protocol. The bots follow the actual activation order.
* **DPS** switch off a shielding golem immediately, including pets and auto attacks. Interrupt Arcane Annihilator. Use safe Power Generators and let ranged DPS slow and kill Poison Bombs while melee keep clear.
* **Healers** cover both tanks and the raid during Incineration Security Measure. Remove Soaked in Poison when possible.
* **Everyone** leave Chemical Clouds and poison puddles. Run to a clear flank with Lightning Conductor or Acquiring Target. On ShatterCore, Flamethrower follows its target throughout the channel. Wait for it to end before returning.

See the [Wowhead Omnotron strategy guide](https://www.wowhead.com/cata/guide/raids/blackwing-descent/omnotron-defense-system-strategy) for the encounter mechanics.

### Maloriak on normal difficulty

Use `.playerbots raid t11 n dps 10` or choose another role and size. Clear the room, use `/raid summon` inside and keep `stay` off. With `AiPlayerbot.ApplyInstanceStrategies` enabled, the bots react when you pull Maloriak.

* **Tanks** keep Maloriak near the cauldron facing the entrance. The off-tank picks up Aberrations and kites them across the entrance, away from the boss. Bring them together at the stairs for Debilitating Slime.
* **Interrupts** stop Arcane Storm immediately. Let the bots handle Release Aberrations. They aim for nine at a time and interrupt further releases during green. Steal or dispel Remedy.
* **Red** stack in front with the main tank to share Scorching Blast. Step to the side if you get Consuming Flames.
* **Blue** spread more than five yards apart. Heal frozen players before ranged DPS break their ice blocks. Keep clear of Shatter.
* **Green** burn the pack during the 15 seconds of Debilitating Slime. If nine are loose below 30% boss health, bot DPS hold boss damage for green. Give them time to clear the pack before pushing through 25%.
* **Final phase** turn Maloriak toward the wall and sidestep Magma Jets. The off-tank picks up the Prime Subjects with damage. Spread out, dodge Absolute Zero, heal through Acid Nova and use raid haste to finish Maloriak.

See the [Wowhead Maloriak strategy guide](https://www.wowhead.com/cata/guide/raids/blackwing-descent/maloriak-strategy) for the encounter mechanics.

### Nefarian on normal difficulty

Use `.playerbots raid t11 n dps 10` or choose another role and size. After the first five bosses, use `/raid summon` beside the Orb of Culmination. Keep `stay` off and `AiPlayerbot.ApplyInstanceStrategies` enabled. Activate the orb, wait for the floor to rise and Onyxia to wake, then drop down. Bots follow once combat starts.

* **Two dragons.** Facing into the arena from the orb, the off-tank pulls Onyxia left and the main tank takes Nefarian right when he lands. Keep their centres more than 50 yards apart. Stand on a wing. Turn Onyxia a quarter turn during Lightning Discharge so her tail faces the raid. A third tank or a mobile damage dealer kites the bone warriors.
* **Targets.** Take Onyxia to about 30%, switch to Nefarian and return to finish Onyxia by 73% on Nefarian or earlier if her charge is high. Expect Electrocute at each 10% of Nefarian's health.
* **Lava.** Take the pillar directly opposite the orb. Swim up and jump onto it, interrupt Blast Nova and kill your Chromatic Prototype. Bots split across all three pillars. Wait for the floor to rise before jumping back down.
* **Final burn.** The main tank holds Nefarian in the centre. The off-tank kites reanimated warriors away from Shadowblaze and the breath. Stack on the boss's side, use raid haste and cover each Electrocute.

See the [Wowhead Nefarian strategy guide](https://www.wowhead.com/cata/guide/raids/blackwing-descent/nefarian-strategy) for the encounter mechanics.

### Chimaeron on normal difficulty

Use `.playerbots raid t11 n dps 10` or choose another role and size. Summon the group inside the room with `/raid summon` and keep `stay` off. Finish Finkle Einhorn's dialogue at the cage to activate the Bile-O-Tron 800. With `AiPlayerbot.ApplyInstanceStrategies` enabled, bots spread out during the wake-up sequence. Check for Finkle's Mixture and let only the main tank approach Chimaeron until he wakes.

* **Tanks** face Chimaeron toward the entrance. The main tank takes Break. The off-tank taunts as soon as Double Attack appears and the main tank taunts back when it disappears. If you chose either tank role, perform your half of the swap.
* **Caustic Slime** requires more than six yards of separation. Keep everyone above 10,000 health under the Mixture and keep the Double Attack tank topped up.
* **Feud** brings the whole raid together behind Chimaeron, toward Finkle's cage. Stack with the bots to share the slimes, then spread back out as the robot recovers.
* **At 24%** stop attacking with the bots. Let Massacre land and give the healers time to restore the raid. If the robot goes offline, stay stacked through Feud. The bots use raid haste for recovery and the final push.
* **Mortality** ends tank swaps. Use absorbs and defensives, kite if targeted, and burn down the boss.

See the [Wowhead Chimaeron strategy guide](https://www.wowhead.com/cata/guide/raids/blackwing-descent/chimaeron-strategy) for the encounter mechanics.

### Atramedes on normal difficulty

Use `.playerbots raid t11 n dps 10` or choose another role and size. Clear both groups of dwarven spirits, summon the raid inside the room with `/raid summon` and keep `stay` off. Ring the Ancient Bell to summon Atramedes. With `AiPlayerbot.ApplyInstanceStrategies` enabled, the bots react when you engage him.

* **Ground** tank Atramedes in the circular arena near the entrance. Melee group behind him near maximum reach. Ranged players spread around the room. Sidestep Sonar Pulses and run clockwise around the boss if Sonic Breath tracks you.
* **Gongs** let the assigned bot ring an Ancient Dwarven Shield to interrupt Searing Flame. Bots can also spend a spare shield to prevent Devastation at high Sound. Use the extra damage window during Vertigo.
* **Air** spread at least six yards apart and move out of Sonar Bombs. If the flame follows you, run along the outer edge. A mobile bot will ring a gong to draw the flame away. If you ring one yourself, start running immediately because the flame will chase you next.
* **Landing** avoid the remaining fire and regroup around the boss. The shields are shared across all phases and each can be used once.

See the [Wowhead Atramedes strategy guide](https://www.wowhead.com/cata/guide/raids/blackwing-descent/atramedes-strategy) for the encounter mechanics.

### Halfus Wyrmbreaker on normal difficulty

Use `.playerbots raid t11 n dps 10` or choose your role and a size of 10 or 25. Enable `AiPlayerbot.ApplyInstanceStrategies` and keep `stay` off. Clear the approach in the Bastion of Twilight. Use `/raid summon` inside the room, between the entrance and Halfus (near X -320, Y -665). Give the assigned bots a few seconds to move into place, then pull Halfus yourself.

* **Releases** follow the weekly rotation. Bots open the cage if active and free the first two responsive adults. On three-adult weeks the third waits until one dies. You can handle a release yourself.
* **Tanks** bring the adds to Halfus. If Slate Dragon is active, swap Halfus at six stacks of Malevolent Strikes once the other tank is clear. If you tank, perform your side of the swap and pick up the adds when relieved.
* **Damage dealers** burn down the whelps together, then focus Storm Rider, Nether Scion, Time Warden and Slate Dragon in that order, skipping inactive dragons. Spread out for Fireballs and interrupt Shadow Nova, especially after the third Furious Roar.

See the [Wowhead Halfus strategy guide](https://www.wowhead.com/cata/guide/raids/the-bastion-of-twilight/halfus-wyrmbreaker-strategy) for the encounter mechanics.

### Valiona and Theralion on normal difficulty

Use your existing Halfus group or create a raid with `.playerbots raid t11 n dps 10` or `.playerbots raid t11 n dps 25`. Clear the approach and use `/raid summon` in the centre of the hall. Keep `stay` off and `AiPlayerbot.ApplyInstanceStrategies` enabled. Pull either dragon to begin.

* **Tank** the grounded dragon in the middle. Only one tank is needed on normal. A second bot tank joins the melee group and can take over if the main tank dies or enters the Twilight Realm.
* **Valiona on the ground** means spreading out for Twilight Blast. Bring Blackout to the group behind Valiona. Wait until everyone is close before dispelling or healing through the absorb. Get behind her when she turns to cast Devouring Flames. Leave the swirling Dazzling Destruction circles immediately.
* **Theralion on the ground** means moving out of Fabulous Flames and sharing Twilight Meteorite behind him. If you get Engulfing Magic, move more than ten yards from allies before casting. If also marked for Meteorite, stop casting while sharing the hit.
* **Deep Breath** warnings name the dangerous lane relative to the entrance and exit doors. Move clear of that lane and avoid the remaining flames. If shifted into the Twilight Realm, use a Collapsing Twilight Portal to return.

See the [Wowhead Valiona and Theralion strategy guide](https://www.wowhead.com/cata/guide/raids/the-bastion-of-twilight/valiona-theralion-strategy) for the encounter mechanics.

### Ascendant Council on normal difficulty

Keep the two tanks in your Bastion group or use `.playerbots raid t11 n dps 10` or `.playerbots raid t11 n dps 25`. Clear the approach, use `/raid summon` near the centre of the room and pull either Ignacious or Feludius. Keep `stay` off and `AiPlayerbot.ApplyInstanceStrategies` enabled.

* **Tanks** split each pair. The main tank takes Ignacious, Terrastra and the Monstrosity. The second tank takes Feludius and Arion. Keep both bosses close for cleave and face Ignacious away from the group.
* **Fire and water** require a quick switch to Ignacious to break Aegis of Flame before interrupting Rising Flames. Interrupt Hydro Lance, run through fire to clear Waterlogged and get away from Feludius for Glaciate. If you tank Feludius, pull him away from the group beforehand and run back as he begins casting.
* **Air and earth** require Swirling Winds from a cyclone for Quake, then Grounded from a gravity well for Thundershock. Wait for each hit before switching. Take Lightning Rod away from allies, dodge Eruption and interrupt Harden Skin and Lightning Blast.
* **Both pairs** transition as soon as one boss reaches 25%. Keep their health close together to minimise the Monstrosity's health.
* **Elementium Monstrosity** is the burn phase. Use raid haste, kite around the perimeter, avoid Liquid Ice and Lava Seeds, and prioritise healing Gravity Crush targets.

See the [Wowhead Ascendant Council strategy guide](https://www.wowhead.com/cata/guide/raids/the-bastion-of-twilight/ascendant-council-strategy) for the encounter mechanics.

### Cho'gall on normal difficulty

Keep both tanks from Ascendant Council or use `.playerbots raid t11 n dps 10` or `.playerbots raid t11 n dps 25`. Clear the room including the two side packs. Use `/raid summon` near the centre, leave `stay` off and pull Cho'gall down the stairs. The strategy starts on engagement with `AiPlayerbot.ApplyInstanceStrategies` enabled.

* **Tanks** swap after every Fury of Cho'gall, including in the final phase. If you are the incoming tank, taunt when the other tank gets the fresh pair of debuffs. The free tank picks up the Corrupting Adherent from either side. Bring it close for cleave, then lead it towards the entrance at about a quarter health. Kill it away from the stack before Fester Blood.
* **Stack behind Cho'gall** to help interrupt Worshipping immediately. Interrupt Depravity, leave Blaze and dodge the landing point of Corrupting Crash. Ranged bots spread during the Adherent wave and prioritise slowing and killing the Blood of the Old God adds.
* **Corruption** needs individual attention. Dispel Accelerated Corruption at 25. When warned of Sickness, move clear and face away from allies. At 100 corruption, direct healing no longer works.
* **At 25% boss health** use raid haste and fight near the foot of the stairs. Interrupt Debilitating Beam, cleave down Darkened Creations and return to Cho'gall between waves.

See [Wowhead's Cho'gall strategy guide](https://www.wowhead.com/cata/guide/raids/the-bastion-of-twilight/chogall-strategy) for the encounter mechanics.

### Shannox on normal difficulty

Use `.playerbots raid t12 n dps 10` or `.playerbots raid t12 n dps 25`, substituting your preferred role. Enable `AiPlayerbot.ApplyInstanceStrategies`, keep `stay` off and use `/raid summon` in a wide clearing on Shannox's patrol. Pull near the middle of the clearing. Give the two tanks time to establish threat before doing damage.

* **Main tank** faces Shannox away from the group. **Off-tank** takes Riplimb to the opposite side. Neither can be taunted. Keep the hounds within 60 yards of Shannox.
* **Kill Rageface first.** Break Face Rage with a single hit of at least 30,000 damage in 10-player mode or 45,000 in 25-player mode. Paladin bots can use Hand of Protection as a backup on a pinned non-tank. Free trapped players and leave imprisoned dogs alone.
* **On Hurl Spear**, move clear of the landing point and the lines of fire. Lead Riplimb into a fresh Crystal Prison Trap when possible. Slow him on the return trip to give both tanks time to drop Jagged Tear.
* **After Rageface dies**, melee work on Shannox and ranged work on Riplimb. Balance damage so Riplimb survives until Shannox reaches about 35%. Finish Riplimb before pushing Shannox below 30%, then use raid haste and defensive cooldowns.

See [Wowhead's Shannox strategy guide](https://www.wowhead.com/cata/guide/raids/firelands/shannox-strategy-overview) for the encounter mechanics.

## Installation

Supported platforms are Ubuntu, Windows, and macOS. Other Linux distributions may work, but may not receive support.

> **Important:** All `mod-playerbots` installations require a custom fork of AzerothCore: [mod-playerbots/azerothcore-wotlk (Playerbot branch)](https://github.com/mod-playerbots/azerothcore-wotlk/tree/Playerbot). The standard AzerothCore repository will **not** work.

### Quick Start

```bash
git clone https://github.com/mod-playerbots/azerothcore-wotlk.git --branch=Playerbot
cd azerothcore-wotlk/modules
git clone https://github.com/mod-playerbots/mod-playerbots.git --branch=master
```

Then build the server following the platform-specific instructions in our **[Installation Guide](https://github.com/mod-playerbots/mod-playerbots/wiki/Installation-Guide)**.

> **Testing branch:** A `test-staging` branch is available with the latest features and fixes before they are merged into `master`. To use it, clone with `--branch=test-staging` instead. Note that this branch may contain unstable or breaking changes — use it at your own risk and only if you are comfortable troubleshooting issues.

### Detailed Guides

| Guide | Description |
|---|---|
| **[Installation Guide](https://github.com/mod-playerbots/mod-playerbots/wiki/Installation-Guide)** | Full step-by-step instructions for clean installs, migrating from existing AzerothCore, Docker setup, adding modules, and updating |
| **[Troubleshooting](https://github.com/mod-playerbots/mod-playerbots/wiki/Troubleshooting)** | Solutions to the most common build errors, database issues, configuration mistakes, crashes, and platform-specific problems |

For additional references, see the [AzerothCore Installation Guide](https://www.azerothcore.org/wiki/installation) and [Installing a Module](https://www.azerothcore.org/wiki/installing-a-module) pages.

## Documentation

The [Playerbots Wiki](https://github.com/mod-playerbots/mod-playerbots/wiki) contains an extensive overview of AddOns, commands, raids with programmed bot strategies, and recommended performance configurations. Please note that documentation may be incomplete or out-of-date in some sections, and contributions are welcome.

Bots are controlled via chat commands. For larger bot groups, this can be cumbersome. Because of this, community members have developed client AddOns to allow controlling bots through the in-game UI. We recommend you check out their projects listed in the [AddOns and Submodules](https://github.com/mod-playerbots/mod-playerbots/wiki/Playerbot-Addons-and-Sub%E2%80%90Modules) page.

## Contributing

This project is still under development. We encourage anyone to make contributions, anything from pull requests to reporting issues. If you encounter any errors or experience crashes, we encourage you [report them as GitHub issues](https://github.com/mod-playerbots/mod-playerbots/issues/new?template=bug_report.md). Your valuable feedback will help us improve this project collaboratively.

If you make coding contributions, `mod-playerbots` complies with the [C++ Code Standards](https://www.azerothcore.org/wiki/cpp-code-standards) established by AzerothCore. Each Pull Request must include all test scenarios the author performed, along with their results, to demonstrate that the changes were properly verified.

We recommend joining the [Discord server](https://discord.gg/NQm5QShwf9) to make your contributions to the project easier, as a lot of active support is carried out through this server.

Please click on the "⭐" button to stay up to date and help us gain more visibility on GitHub!

## Acknowledgements

`mod-playerbots` is based on [ZhengPeiRu21/mod-playerbots](https://github.com/ZhengPeiRu21/mod-playerbots) and [celguar/mangosbot-bots](https://github.com/celguar/mangosbot-bots). We extend our gratitude to [@ZhengPeiRu21](https://github.com/ZhengPeiRu21) and [@celguar](https://github.com/celguar) for their continued efforts in maintaining the module.

Also, a thank you to the many contributors who've helped build this project:

<a href="https://github.com/mod-playerbots/mod-playerbots/graphs/contributors">
  <img src="https://contrib.rocks/image?repo=mod-playerbots/mod-playerbots" />
</a>
