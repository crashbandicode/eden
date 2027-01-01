# User Handbook - Multiplayer

Play over the internet: one player creates a room and reads out a short code, the others type it in. Usually nothing on your router needs changing.

## How do you want to play?

| I want to | Go to |
| --- | --- |
| Play with friends by room code, on Eden or on a Switch | [Room codes](#direct-connection-p2p-with-a-room-code) |
| Play online with Pando or OpenSmash in Smash | [Switch, Pando and OpenSmash](#switch-pando-and-opensmash) |
| Use a public room server, or run my own | [Room servers](MultiplayerServerRooms.md) |
| Share one screen with a friend who is somewhere else | [Local co-op](MultiplayerServerRooms.md#multiplayer-for-local-co-op-games) |

## Direct Connection (P2P) with a Room Code

| Step | What to do | Watch |
| --- | --- | --- |
| **Start Smash** | Wait for the main menu before you create or join a room. | |
| **Create** | Desktop: **Multiplayer → Direct Connection (P2P)...**, enter a nickname, **Create Room**.<br>Android: **Multiplayer → Direct connection (P2P) → Create room**.<br>Read out the code, or press **Copy**. | <video src="https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/media/blob/5f5d47d926cdba05131464f63a2e29597cc363c0" autoplay muted loop playsinline controls></video><br>[Room code](https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/src/branch/main/docs/media/eden-create-room.mp4)<br>Watch: the code appears, then the first player joins (2/8). |
| **Join** | Open the same window, type the code, press **Join**. | *Clip follows* |
| **Play** | In Smash, open **Local Wireless**. One player opens a room, the others ask to join, and that player **accepts** each one. Then play your match. | <video src="https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/media/blob/de79b6fbad282d1ad1ca7e957b4d03f2f27734df" autoplay muted loop playsinline controls></video><br>[Eight players](https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/src/branch/main/docs/media/eden-030-eight-players.mp4)<br>Watch: eight join by code, then a match starts (Eden 0.3.0). |

| About the code | |
| --- | --- |
| How many players? | Eight in a room made with Eden. Four in a room made on a Switch. |
| How long does it last? | A new one appears every 5 minutes. The old one still works for 60 seconds. The host can press **New Code** to get one sooner (0.3.4). |
| How do I type it? | Capitals and the hyphen are optional. O counts as 0, I and L as 1. |
| Does it work at home too? | Yes. Joining takes a few seconds. The code is looked up on the public network, so it needs an internet connection (0.3.4). |

While you are in a room, you automatically help carry other players' gameplay when that gives them a better connection. This averages about 0.5 Mbit/s up and down, about 1 Mbit/s at busy moments, with a cap of 3 Mbit/s. [More](MultiplayerDetails.md#faster-routes)

If you can't reach the room's creator directly, another player in the room or a volunteer passes your request on and carries your connection. The creator still decides who gets in. This needs 0.3.2 or later on the new player, the creator and the player in between. If the volunteer who carries you leaves, a second one takes over (0.3.4). [More](MultiplayerDetails.md#joining-through-another-player)

**Volunteering** (a box in the same window, off by default): Volunteering lets you carry another room's connection. Your device can see both network addresses and the timing and sizes of packets. It cannot read the room code or gameplay or access the keys that protect it.

## Switch, Pando and OpenSmash

**Nintendo Switch:** a modded Switch with the Smash Switch Connect plugin joins the same rooms by code. [Install](https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/src/branch/main/docs/INSTALL.md) · [Rooms](https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/src/branch/main/docs/ROOMS.md)

**Pando and OpenSmash:** the same plugin, in Eden or on a Switch, points Smash's **Online** button at these services. [Online services](https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/src/branch/main/docs/ONLINE-SERVICES.md) · [Signing in](https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/src/branch/main/docs/SIGN-IN.md)

## It doesn't work

| Message | What to do |
| --- | --- |
| **Enter the room code** or **Enter the 8-character room code** | Type the whole code. |
| **Enter a nickname (4–20 characters)** | Set one. On Android it is your username in the settings. |
| **Room not found. Check code and version.** | Ask for the current code. Update Eden. |
| **Could not connect. Check code, version and network.** | See [why can't we connect](MultiplayerDetails.md#why-cant-we-connect). |
| **No direct path to a player** | See [why can't we connect](MultiplayerDetails.md#why-cant-we-connect). |
| **Could not reach the DHT** | Check your internet connection. A VPN or network may be [blocking it](MultiplayerDetails.md#why-cant-we-connect). |
| **Update required**, **Version mismatch!** or **Wrong version** | Everyone installs the newest version. |
| **Room full**, **Room is full** or **Unable to connect to the room because it is already full.** | Every place is taken. |
| **Unable to connect to the host** or **Could not connect** | Join again with the current code. |
| **Username is already in use or not valid** or **Username already taken** | Pick another nickname. |
| **LAN Online is on. Turn it off in Eden's settings and restart Eden to use a room code.** (desktop) | Do that. |
| **No valid network interface is selected.** (desktop) | Choose your network under **Configure → System → Network**. |
| **Leave the current room before starting a direct connection.** (Android) | Leave the room first. |
| **Closing the previous attempt. Try again in a moment.** | Wait a moment. |
| **The code expired. Players in the room stay; create a new code to admit more.** | Press **New Code**. |
| **The room expired.** | Create a new room. |
| **Room closed**, **Connection to room lost** or **Lost connection** | Join again, or make a new room. A room closes when its host leaves and [nobody can take it over](#leaving-and-handing-over). |
| **Creating a room failed** or **Could not open a UDP socket.** | Restart Eden and try again. |
| Smash cannot use Local Wireless or Online | Turn **Airplane Mode** off. Desktop: **Emulation → Configure... → Network**. Android: **Settings → Advanced settings → Applets**. It is off by default since 0.3.1. |

## Leaving and handing over

When the host leaves, another player takes the room over and the others stay. In Eden, press **Hand over room** or just leave. On a Switch, leave the lobby in Smash (0.3.4).

| Good to know | |
| --- | --- |
| How often? | As often as you like. From the second change on, everyone in the room needs 0.3.4, on the Switch too; otherwise the room closes. |
| During a match? | The match ends. The room goes on. |
| Who takes it? | An Eden player first. A Switch only if four or fewer players stay. For a room made with Smash Switch Connect, the Eden player needs 0.3.4. |
| When does the room close instead? | If five or more stay and only a Switch could take it, if nobody can reach all the others directly, or if the host's game crashes. |
| What if somebody has an older version? | They can lose the room. A Smash Switch Connect before 0.3.4 often misses the new host. Everybody should update. |

[Hand-over messages](MultiplayerDetails.md#handing-the-room-over)

## What works together

| You have | Plays with |
| --- | --- |
| This fork or Smash Switch Connect, any version from 0.3.0 to 0.3.4 | Each other. Joining through another player or a volunteer needs 0.3.2. A second volunteer needs 0.3.4 on you and the creator. |
| Anything older | Not with 0.3.0 or later. Update. |

[More about versions](MultiplayerDetails.md#compatibility)
