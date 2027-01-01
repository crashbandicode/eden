<!--
# SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-FileCopyrightText: 2018 yuzu Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later
-->
<!-- lang: en-GB -->

<h1 align="center">
  <br>
  <a href="https://git.eden-emu.dev/eden-emu/eden"><img src="./dist/qt_themes/default/icons/256x256/eden.png" alt="Eden" width="200"></a>
  <br>
  <b>Eden</b>
  <br>
</h1>

<h4 align="center"><b>Eden</b> is a free and open-source (FOSS) Switch 1 emulator started by developer Camille LaVey.
<br>
Written in C++, with builds for Windows, Linux, macOS, Android, FreeBSD and more.
</h4>

<p align="center">
    </a>
    <a href="https://discord.gg/HstXbPch7X">
        <img src="https://img.shields.io/discord/1367654015269339267?color=5865F2&label=Eden&logo=discord&logoColor=white"
            alt="Discord">
    </a>
    <a href="https://stt.gg/qKgFEAbH">
        <img src="https://img.shields.io/revolt/invite/qKgFEAbH?color=d61f3a&label=Stoat"
            alt="Stoat">
    </a>
</p>

<p align="center">
  <a href="#compatibility">Compatibility</a> |
  <a href="#contribute">Contribute</a> |
  <a href="#building">Building</a> |
  <a href="#download">Download</a> |
  <a href="#license">License</a>
</p>

## Compatibility

The emulator is capable of running most commercial games at full speed, provided you meet the necessary hardware requirements.

A list of supported games will be available in future. Please be patient.

Check out our [website](https://eden-emu.dev) for the latest news on exciting features, monthly progress reports, and more!

[![Packaging status](https://repology.org/badge/vertical-allrepos/eden-emulator.svg)](https://repology.org/project/eden-emulator/versions)

## Contribute

To contribute to Eden; be it financially, code, bug reports, or otherwise, see our [Contributing guidelines](./CONTRIBUTING.md).

## Documentation

We have a user manual! See our [User Handbook](./docs/user/README.md).

Try the [input macro GIF walkthrough](./docs/user/InputMacrosTutorial.md) to record a route and create branches from it.

## Building

See the [General Build Guide](docs/Build.md)

For information on provided development tooling, see the [Tools directory](./tools)

## Download

You can download the latest releases from [our release page](https://git.eden-emu.dev/eden-emu/eden/releases).

Save us some bandwidth! We have [mirrors available](./docs/user/ThirdParty.md#mirrors) as well.

## License

Eden is licensed under the GPLv3 (or any later version). Refer to the [LICENSE.txt](https://git.eden-emu.dev/eden-emu/eden/src/branch/master/LICENSE.txt) file.

## Special thanks

Super special thanks to Cloudflare for preventing the git server from blowing up.

- Yuzu
- Ryujinx
- Sudachi
- Citron
- Torzu
- Suyu
- Ryubing

And everyone who continues or had contributed to the project! <3

## Topologies covered

This fork adds room-by-code multiplayer (**Multiplayer → Direct Connection (P2P)**, see the [how-to](./docs/user/Multiplayer.md#direct-connection-p2p-with-a-room-code)). A room holds up to eight players. Gameplay goes straight between players who can connect directly; others are reached through the room creator or through another player in the room. Players in a room automatically help carry each other's gameplay when that gives a better connection. This averages about 0.5 Mbit/s up and down, about 1 Mbit/s at busy moments, with a cap of 3 Mbit/s. See [how players connect](./docs/user/MultiplayerDetails.md#how-players-connect). Since 0.3.2, a player who can't reach the room's creator directly can join through another player in the room or a volunteer ([joining through another player](./docs/user/MultiplayerDetails.md#joining-through-another-player)). Since 0.3.4, a player carried by a volunteer moves to a second one if the first leaves, and a room can go on with a new host when its host leaves. 0.3.4 also fixes a graphics error that could crash Eden in the middle of a game. It also fixes a fault on Android that now and then left Smash without a picture after loading. Eden keeps the shaders it translated, so Smash starts faster: on a Galaxy S21, the shader loading screen takes about 3 seconds, and about 8 at the first start after an update.


These network layouts were tested for the 2026-12-23 release, with two players per room. Counts refer to connection attempts, not gameplay sessions. Rows marked † ran on `e4e61be`, the parent of the release commit `72a001b`, which updates messages and handles blank entries separately. "SSC" is the Smash Switch Connect plugin, which uses the same room codes inside the game on a Switch or in Eden.

| Layout | What was run | Result |
| --- | --- | --- |
| Same network | Eden desktop app on Windows ↔ the Linux command-line tool of the same build, each side hosting once | 2 of 2 connected |
| Same network | SSC ↔ Eden, each side hosting: 2 rows across two machines† and 2 rows on one machine† | 4 of 4 connected |
| Linux ↔ Windows | Linux ↔ Windows with the tool of the same build, five rows: the exact code with each side hosting, lower case without hyphen, O/I/L typed for 0/1, and the previous code inside its 60-second grace† | 5 of 5 connected |
| Internet through a VPN exit | SSC ↔ Eden, each side hosting once | 2 of 2 connected |
| Phone on mobile data (carrier NAT) | Switch (SSC) ↔ Android phone (Eden), 2 rows each way; desktop Eden ↔ phone, 1 row each way; Switch SSC ↔ phone SSC, 1 row | 7 of 7 connected |
| Switch ↔ phone | The phone on mobile data hosts and the Switch joins: 1 row. The Switch hosts and a second phone joins: 1 row†. These two checks are separate from the seven above | 2 of 2 connected |
| Simulated symmetric NAT | One side gets a new source port for every destination (simulated in network namespaces on one Linux machine). The other side uses endpoint-independent mapping, with open filtering and with address-restricted filtering; 2 rows for each filter and hosting direction. Every row showed the real port differing from the advertised one, and the other side learning, authenticating and using it, with no relay (that release had none) | 8 of 8 connected |
| One live contact | Every default bootstrap server and all but one remembered contact muted, both roles, 5 rows each, over the internet path | 10 of 10 connected |

**0.3.4**

| What was run | Result |
| --- | --- |
| The volunteer who carries a player disappears during play; a second volunteer is ready (simulated network) | The player stayed; the longest pause was under one second |
| The same, with no second volunteer in reach (simulated network) | That player's connection ended; nobody else lost anything |
| The host leaves a room of four, all on Eden (simulated network) | Another player took the room over in about two seconds |
| The host leaves a room of six, and nobody who stays can host more than four (simulated network) | The room closed for everyone; each player was told |
| A Smash Switch Connect player creates a room of three and leaves after the first match; an Eden player takes the room over | The other player followed; the two played a second match to Results |
| The Eden creator of a room of three leaves during a match; a Smash Switch Connect player takes the room over | The other player followed, the one who left joined again with the new code, and the three played a match to Results |
| One player's game is stopped by force, then the Eden creator leaves at once | The hand-over gave up after three seconds and the room closed; a new room could be made right away |
| Windows: Smash starts to the main menu, Eden creates a room, a player on Linux joins and leaves | Worked |
| Android (Galaxy S21): Smash starts to the main menu; the phone joins a room made on Windows and leaves | Worked; no picture errors in the opening film and the menus |
| Android (Galaxy S21) creates a room and asks for a new code; Eden on Windows joins with it on the same network; one match of two | Match to Results on both |

In the rows with Smash Switch Connect, the plugin ran in Eden on Linux PCs, not on a Switch. These rows and the two start tests ran on 0.3.4 test builds, made before the faster shader loading and the new connection code were added. The match with the phone ran on a later test build that has both.

**0.3.2** (December 30, 2026)

| What was run | Result |
| --- | --- |
| A Nintendo Switch (Smash Switch Connect 0.3.2) creates a room; a player in Eden joins, loses their connection for two seconds during the match, and leaves afterwards | The match went to Results; nobody was disconnected |
| Players on the published Eden 0.3.1 and Smash Switch Connect 0.3.1 join a Switch room made with 0.3.2 | They joined and left; the room stayed |
| Eden creates a room; the Switch and a second Eden player join; the creator loses its connection for two seconds during the match | All three reached Results |
| A new player who cannot reach the creator joins through another player, or through a volunteer, in rooms of up to eight (simulated network) | Joined each time, also when the room was busy |
| The player who carries someone leaves; another player takes over (simulated network) | The connection went on; nobody lost their seat |
| A player's direct path to the creator breaks during play (simulated network) | Went on through another player |
| Two players lose their connection for three seconds and come back on new ports (simulated network) | Both kept their seats; one round of messages to the creator was lost |

Joining through another player or a volunteer was tested on a simulated network, not yet on a Switch.

**0.3.1** (December 29, 2026)

| What was run | Result |
| --- | --- |
| Eden on Windows creates a room; Eden on Linux, Eden on an Android phone and a Nintendo Switch (Smash Switch Connect 0.3.1) join by code | A match of three and a match of four to Results; nobody was disconnected |
| Two players with a slow connection to each other, and a third in the room who is close to both (simulated network) | Ping 51 ms; with 0.3.0 it was 130 ms |

In the match of four, the game ran a little slower while the phone's fighter was in it.

**0.3.0 rooms and matches** (December 27 and 28, 2026; most on test builds made before the released files)

| What was run | Result |
| --- | --- |
| Four players, SSC and Eden, in an Eden room; some connected directly | Match to Results |
| Eight in one room (all on Eden in this run) | All eight joined by code; three of them played a match to Results; then a hand-over with seven staying |
| Five players (two Eden, three SSC) in an Eden room; the creator hands over after two matches | Matches of four to Results, two before and one after the hand-over |
| Room created by an SSC player: two SSC and two Eden players, all in Eden | One match of four to Results |
| Four players, one pair relayed by a third guest who turned it on | Two matches to Results |
| Four players, a volunteer relaying between an SSC player and an Android player | About 2 min 18 s of battle with nothing missing; our test tool cut the match short |
| One player with 2 % packet loss added | Match to Results |
| Simulated network, Eden players only, no game | 50 of 59 scenarios passed; 9 expected or already known results |

**0.3.0 with a Nintendo Switch** (Smash Switch Connect 0.3.0, December 28, 2026)

| What was run | Result |
| --- | --- |
| The Switch creates a room; two Eden players and one SSC player in Eden join\* | Match of four to Results |
| Eden on Windows creates a room; the Switch, Eden on Linux and one SSC player in Eden join\* | Match of four to Results, then the creator handed the room to the Switch and the other two stayed |
| The Switch creates a room; Eden on Windows joins | Match of two to Results |

\* These two ran an earlier 0.3.0 file of Smash Switch Connect. The released file differs from it only in how Pando's certificate is checked.

**Not covered or not measured**

- Joining fails if one side has symmetric NAT and the other has symmetric or port-restricted NAT.
- Port-restricted NAT on both sides: not measured.
- The 2026-12-23 table above has no 0.3.0 runs; those are in their own table.
- The phone carrier's NAT type was not measured.
- On one of our test machines, two windows running on that same machine did not connect to each other (4 of 4 attempts†). This is that one machine: players on the same network connect, as the table shows, and two windows on another machine did too.

**Matches.** The counts above are connection attempts. Once a room is connected, games run as in any LAN room; the maintainer played matches by hand over rooms by code on the same network and on the hardware above.

**Tested with upstream Eden.** SSC v0.2.6 was tested on stock upstream Eden v0.2.1 for Linux on 2026-12-23, with Skyline, ARCropolis and SSC only. Upstream on a VPN exit ↔ upstream on the home network, upstream ↔ Switch, and upstream ↔ phone on mobile data all connected (the maintainer's hand test). Upstream Eden's own room dialog has no room codes; there the codes come from SSC.
