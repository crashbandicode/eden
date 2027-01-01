# User Handbook - Multiplayer details

How room codes work, and what their limits are. To just play, see [Multiplayer](Multiplayer.md).

## How players connect

- Players find each other on the public BitTorrent DHT, then open a direct path. Two players at home do this too: the host's address at home is in the room's entry, readable only with the code. Until 0.3.3, Eden also searched the home network itself.
- Gameplay goes straight between two players who can connect directly.
- Two players in the same house can connect directly, even when the room's creator is somewhere else.
- Two guests who cannot connect directly reach each other through the room creator, or through a third player in the room.
- Creating or joining a room publishes your public IP address and port on the DHT, where anyone who looks up the code can see them.

## Faster routes

Players in a room automatically help carry each other's gameplay when that gives a better connection. This averages about 0.5 Mbit/s up and down, about 1 Mbit/s at busy moments, with a cap of 3 Mbit/s. There is no switch for it. You cannot read or change what you carry. On desktop, the room window shows, for example, **Routing for 2 players in this room** while you do it.

| Topic | What to know | Watch |
| --- | --- | --- |
| When it is used | Only when the route through another player in the same room is clearly faster than the direct one. | <video src="https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/media/blob/34ca134f94871a9d92aeb93d9f9f7b109fd0ad43" autoplay muted loop playsinline controls></video><br>[0.3.0 and 0.3.1 side by side](https://git.syntaxbyexample.com/intpa/ssbu-eden-connect/src/branch/main/docs/media/eden-031-faster-route.mp4)<br>Watch: the ping above each side (simulated network). |
| Who needs 0.3.1 or later | The room's creator, both players of a pair and the one in between. Otherwise that pair plays as before. | |
| After a hand-over | Faster routes stay off for the players who stay, until the room is made again. Blocked connections still work as in 0.3.0. | |
| Wrong timing reports | A player's program that reports wrong timing on purpose can make up to two pairs' connections slower. It cannot read or redirect them. | |

## Joining through another player

If you can't reach the room's creator directly, another player in the room or a volunteer passes your request on and carries your connection. The creator still decides who gets in. Looking for a volunteer can take up to 30 seconds.

| Topic | What to know |
| --- | --- |
| Who needs 0.3.2 or later | The new player, the creator and the player in between. |
| Router of the player in between | As for a direct join: joining fails if one side has symmetric NAT and the other has symmetric or port-restricted NAT. |
| If the carrier leaves | If a player in the room carries you, another player takes over and your match goes on; if nobody else can reach you, you join again. If a volunteer carries you, your Eden looks for a second one while you play, and it takes over if the first leaves. The match pauses for up to about two seconds. With no second volunteer your connection ends; join again with the room code. |
| Who needs 0.3.4 for the second volunteer | You and the creator. The volunteers need 0.3.2 or later. |
| When the creator is on a Switch | One replacement per match. The next one is prepared after it. |
| How many | One player can help up to four others at once, within its data cap. |
| After a hand-over | Joining through a player stays off until the room is made again. |
| Volunteering | A box in the Direct Connection (P2P) window, off by default. Volunteering lets you carry another room's connection. Your device can see both network addresses and the timing and sizes of packets. It cannot read the room code or gameplay or access the keys that protect it. |

## Why can't we connect?

| Situation | What happens | What to do |
| --- | --- | --- |
| One side has symmetric NAT and the other has symmetric or port-restricted NAT | Joining the creator fails, unless a player in the room or a volunteer can reach both (0.3.2). | Let someone else create the room, or use a [room server](MultiplayerServerRooms.md). |
| A network or VPN blocks the public lookup | You cannot create a room by code or join one, also not in the same house (0.3.4). | Turn the VPN off, or let a friend create the room. |
| Players in one house use a VPN | They find each other by room code, unless the VPN blocks the home network or the public lookup. | Turn the VPN off if they do not. |

## Room codes

| Question | Answer |
| --- | --- |
| What does it look like? | Eight letters and digits, XXXX-XXXX. |
| How long does it last? | A new one appears every 5 minutes, or when the host presses **New Code** (0.3.4). The previous one keeps working for 60 more seconds. |
| How do I type it? | Capitals and the hyphen are optional. O, I and L are read as 0, 1 and 1. |
| Who can get in? | Eight in a room made with Eden, the creator included. Four in a room made with Smash Switch Connect. |

## Handing the room over

A creator using Eden can leave without ending the room for the others: press **Hand over room** in the room window, or just leave or close the room. The button appears once at least one guest is in the room. The room pauses for about a second.

A creator using Smash Switch Connect 0.3.4 hands the room over by leaving its lobby in Smash. With an older version its room closes for everyone.

| Who can take the room over | |
| --- | --- |
| First | An Eden player on 0.3.4 with a direct connection to every other player who stays. |
| Otherwise | A Switch, or an Eden from before 0.3.4, with such connections, if four or fewer players stay. A Switch then holds four, even if the room held eight before. |
| Nobody | The room closes for everyone. This also happens when five or more stay and only such players could take it. |
| A guest on an older version | Can lose the room: a Smash Switch Connect before 0.3.4 often misses the new host. Update it. |
| Room made with Smash Switch Connect | An Eden from before 0.3.4 cannot take it over. If it is the one chosen, the room closes for everyone. Update Eden to 0.3.4. |

One of the guests takes the room over and the others follow. Each keeps its place and room address. The creator stays until the hand-over is done, for at most 20 seconds, and then leaves. The new host's room keeps taking new players.

| Message | Who sees it | What it means |
| --- | --- | --- |
| **Handing the room over… stay in the room** | Creator | The hand-over is running. |
| **Room handed over · you can leave** | Creator | A guest has set up the room as its new host. The others join it there. |
| **Hand-over did not finish · the room closes when you leave** | Creator | No guest can take the room, or none could in time, or a player left meanwhile. |
| **Not ready to hand over · try again in a moment** | Creator | A player has just joined and is not set up yet. |
| **You host this room now** | The guest that took the room | The players who return stay, and new players can join. |
| **Room has a new host** | The other guests | Shown for three seconds. |

A room can change its host any number of times, also back to an earlier host. From the second change on, everyone in the room needs 0.3.4, on the Switch too. If an older version is in the room, or was there at an earlier change, it closes at once when its host leaves. A match is not carried over: it ends with the old host. If the host's game crashes, the room closes.

If the host leaves a local room in Smash, the others can see an error window (2054-2618). OK returns them to the main menu. The room by code goes on: open **Local Wireless** again, on a Switch within 60 seconds, and one player opens a new room in Smash.

## Compatibility

Everyone in a room needs a version from 0.3.0 to 0.3.4: this Eden fork, or the Smash Switch Connect (SSC) plugin, so Eden and SSC players can join each other. The versions can share a room; the faster routes of 0.3.1 need 0.3.1 or later on the room's creator and on the players who use or carry them, and joining through another player or a volunteer needs 0.3.2 or later on the new player, the creator and the player in between. A second volunteer needs 0.3.4 on the player and the creator. An SSC creator's room holds four players, an Eden creator's room holds eight. Matches of four with Eden and SSC players have been played in both.

Older builds cannot share a room with 0.3.0 or later. If a 0.3.0 player tries an older room, the message is usually **Update required**. Eden 2026.12.26 trying a 0.3.0 room says the other player's Eden uses an incompatible direct-connection version. SSC 0.2.8 says **Could not connect. Check code, version and network.**

## Room addresses (known limitation)

Each player gets a room address. When the room forwards a game or local-wireless message to one player, it checks the sender and looks up the destination separately.

- **Sender checks.** The room checks the source address against the sending connection. Pair traffic belongs to a session between two members. Room controls use the authenticated connection for that particular stay in the room. The authenticated player list belongs to one room generation.
- **Destination checks.** For a message forwarded by room address alone, the room looks up whoever holds that address when it forwards the message. A delayed message can therefore reach a replacement player.
- **Reuse interval.** The automatic allocator works around the pool in order, skipping occupied and reserved addresses. In a typical small room, about 253 automatic grants separate uses of an address. There is no guaranteed minimum after a player leaves. The cursor may already be close to that address. A requested address can affect which slots the allocator skips, and a new host starts after its own address.
- **Why it is accepted:** about 253 grants inside one room is enough for private rooms. Generation-aware addressing is to be reconsidered if Eden adds persistent public matchmaking rooms.

## Remembered contacts

Eden remembers DHT contacts that answered in earlier rooms, so it can try them when you open another room.

**Advanced:** to turn this off on desktop, close Eden and put these two lines in the `[UI]` section of `qt-config.ini`: `Multiplayer\p2p_routing_cache\default=false` and `Multiplayer\p2p_routing_cache=false`. On Android, run `adb shell setprop debug.eden.p2p.routing_off 1` (resets on reboot).
