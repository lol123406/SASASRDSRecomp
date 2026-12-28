# Local multiplayer over LAN / VPN (native ARM7 wireless service)

User request (2026-12-26): replace the DS wireless multiplayer with local multiplayer between Android
devices on a LAN, usable over the internet through a VPN (Tailscale/ZeroTier/...). 8 devices were
connected for testing.

## Approach

The game's network code (Sumo's session classes + NitroSDK WM ARM9 library) stays unchanged.
The DS ARM7 (not recompiled) normally runs the wireless driver; the port reimplements that ARM7
service natively (`runtime/src/wm7.c`, PXI FIFO tag 10), the same way sound/touch/RTC are done in
`arm7hle.c`, and carries the frames over UDP (`runtime/src/net_udp.c`). Any DS game built on this
SDK's WM library could reuse it.

## The game's network layer (CS3E, reverse engineered 2026-12-26)

- Network manager `*0x027E018C` (object, `+0x28` = active session). Script natives lib 7
  (table 0x02108668, 113 entries) drive it. `n7_0` = create client session (type 2, FE_NetworkJoin
  on entry: scanning), `n7_1` = host session (type 1, args 1,4 = min/max players), `n7_2` = WFC
  session (type 3, FE_WFC_Connect).
- Session base ctor `FUN_02043228` (own OS thread, proc `0x020432CD`, message queue; commands are
  posted with `FUN_0204349c/FUN_020434c4` + `FUN_0204350c(session, msg, timeout)`).
  - type 1 host: ctor `FUN_02046f74`, vtable 0x02107AEC, command handler `FUN_020472a4`
    (0 start (`FUN_02047828`), 1 start parent, 2 end, 3/4 entry off/on, 5 set game info, 6, 7 send
    reliable, 8/9 relay), WM callbacks: init `0x020476FC`, measure `0x02047764`, parent
    `0x020480AC` (via thunk 0x02047AC9), StartMP `0x020482B8`, port recv `0x02048398`
    (relays to other children, delivers own part to `FUN_02042374`), port send done `0x02047FE4`
    (frees the buffer at +0x14), indications `0x0204801C`. Teardown `FUN_02047adc`.
  - type 2 client: ctor `FUN_02045390` (16 scan slots of 200 bytes: +0 time, +4 id, +8 WMBssDesc
    copy 0xC0, so +0x58 = userGameInfo 0x70), command handler `FUN_02045784`, scan `FUN_02046cfc`
    + callback `0x020466A0`, connect `FUN_020462a4` + callback `0x02046948`, StartMP cb
    `0x02046AF4`, port recv `0x02046BE4`, ind cb `0x020465C4` (state 0x10 BEACON_RECV copies the
    parent's userGameInfo = lobby info while connected), teardown `FUN_02045de4`.
- GGID 0x008002D2, parentMaxSize 0x160, childMaxSize 0x58, userGameInfo 0x70 bytes, 4 players max.
- Game packet header (u32): bits 0-7 type (0x37 data, 0x39 player list...), bits 12-15 destination
  player mask (bit 0 = host), bits 16-31 length. Star topology: clients send to the host, the host
  relays to the other clients. Port 12 (sequential = reliable, ordered) and port 4 (unreliable).
- `0x020487EC..0x02048CC8` = WFS-style parent/child file service (download play), not used by
  multi-card play.

## NitroSDK WM ARM9 library (0x020DD800-0x020E0400)

Commands: `FUN_020de158(apiid, nargs, args...)` / `FUN_020de1cc(struct, size)` take one of 10
command buffers (0x0212B040, 0x100 each), write `u16 apiid` at +0 and u32 args from +4, send the
pointer with PXI tag 10. **The ARM7 must set bit 15 of the buffer's apiid when done**, else the
buffer is never reused (WM_ERRCODE_FIFO_ERROR 8).

| apiid | function | args (cmd +4..) |
|---|---|---|
| 0 | WM_Initialize (`0x020DEB44`; WM_Init `0x020DDF3C` sets up the 0xF00 system buffer) | wm7buf, status, fifoBuf, ... |
| 1 | WM_Reset `0x020DEB90` | - |
| 2 | WM_End | - |
| 4 / 6 | WM_Disable `0x020DEAC8` / WM_PowerOff `0x020DEB18` | - |
| 7 | WM_SetParentParameter `0x020DEBE0` | WMParentParam* (0x40) |
| 8 | WM_StartParent (`0x020DEC9C`) | powerSave |
| 9 | WM_EndParent `0x020DECE8` | - |
| 0xB | WM_EndScan `0x020DEDE4` | - |
| 0xC | WM_StartConnectEx `0x020DEE0C` | struct: +4 bssDesc*, +8 ssid[24], +0x20 powerSave, +0x26 authMode |
| 0xD | WM_Disconnect `0x020DEE90` / WM_DisconnectChildren `0x020DEF18` | aid bitmap |
| 0xE | WM_StartMP `0x020DF0D4` | struct: +4 recvBuf, +8 recvSize/2, +0xC sendBuf, +0x10 sendSize |
| 0xF | WM_SetMPDataToPortEx `0x020DF188` | data, size, destBitmap, port, prio, callback, arg |
| 0x10 | WM_EndMP `0x020DF258` | - |
| 0x18 | WM_SetGameInfo `0x020DFCAC` | userGameInfo (copied to 0x0212BA40), size, ggid, tgid, attr |
| 0x1E | WM_MeasureChannel `0x020DFD8C` | struct: +8 channel |
| 0x21 | WM_SetEntry `0x020DFDD4` | enabled |
| 0x23 | WM_SetMPParameter (`WM_SetMPFrequency` `0x020DF15C`) | struct |
| 0x26 | WM_StartScanEx `0x020DED10` | struct: +4 scanBuf, +8 size, +0xA maxChannelTime, +0xC bssid |

System buffer (0xF00, from WM_Initialize): +0 wm7buf ptr (= buf+0x200, 0x300 bytes, ARM7-only),
+4 status ptr (buf+0x500, 0x800; WM_ReadStatus copies 2000 bytes), +0x10 fifoBuf (buf+0xE00),
+0x18 + apiid*4 callbacks, +0xCC port callbacks, +0x10C port args, +0x14C connected bitmap (u32),
+0x150 own aid. Global 0x0212AF88 (+0 init flag, +4 system buffer).

Status fields read by the ARM9 library: +0 state (WM_STATE_*: 0 READY 1 STOP 2 IDLE 5 SCAN
6 CONNECT 7 PARENT 8 CHILD 9 MP_PARENT 10 MP_CHILD), +0xC MP running (u32), +0x3C / +0x3E MP
send/recv size, +0x72 recv buffer size, +0x7C send buffer ptr, +0x9C size-check off, +0xBC link
level, +0xC6 child ready for MP (1), +0xE8 WMParentParam copy (+0xF8 = maxEntry), +0x182 connected
child bitmap, +0x188 own aid.

ARM7 -> ARM9: PXI tag 10 word with the address of a callback record (receive handler
`0x020DE2B0`). It dispatches by apiid at +0 (callback table), 0x80 indication, 0x81 port send
(calls the callback at +0x1C with apiid set to 0xF), 0x82 port receive (port at +6; fills arg +0x1C
and bitmap +0x22). For apiid 8/0xC with state CONNECTED/DISCONNECTED it updates +0x14C/+0x150
itself and notifies the port callbacks. After the callback it sets bit 15 of the record's apiid
(unless the record is fifoBuf): the port uses that as "record consumed".

Record layouts (checked against the game's callbacks):
- WMCallback {apiid, errcode, wlCmdID, wlResult}.
- StartParent: state @8, mac @0xA, aid @0x10, reason @0x12, ssid[24] @0x14, parentSize @0x2C, childSize @0x2E.
- StartConnect: state @8, aid @0xA, reason @0xC, mac @0x10, parentSize @0x16, childSize @0x18.
- StartScanEx: state @8 (4 not found, 5 found), bssDescCount @0xE, bssDesc*[16] @0x10, linkLevel[16] @0x50.
- StartMP: state @4 (10 MP_START).
- PortRecv (0x82): state @4 (0x15), port @6, recvBuf @8, data @0xC, length @0x10, aid @0x12, mac @0x14, seqNo @0x1A, arg @0x1C, myAid @0x20, bitmap @0x22, ssid @0x24, reason @0x3C, maxSend @0x40, maxRecv @0x42.
- PortSend (0x81): state @8 (0x14), port @0xA, dest @0xC, rest @0xE, sent @0x10, data @0x14, size @0x18, seqNo @0x1A, callback @0x1C, arg @0x20.
- Indication (0x80) BEACON_RECV: state @4 (0x10), tgid @6, gameInfoLength @0xA, WMGameInfo @0xC (userGameInfo @0x1C).
- MeasureChannel: channel @8, ccaBusyRatio @0xA.
- WMBssDesc (0xC0): length(halfwords) @0, bssid @4, channel @0x36, gameInfoLength @0x3C, WMGameInfo @0x40 {magic 1, ver, platform, ggid @+4, tgid @+8, userGameInfoLength @+0xA, attribute @+0xB, parentMaxSize, childMaxSize, userGameInfo @+0x10}. The game keeps a parent only if gameInfoLength = userLen + 0x10 in 0x10..0x80, magic 1, length = (gameInfoLength + 0x41) / 2, ggid matches.

Teardown order the game walks by status state: host MP_PARENT -> EndMP, PARENT -> DisconnectChildren
or EndParent, IDLE -> PowerOff, STOP -> Disable, else Reset, READY -> WM_Finish; client MP_CHILD ->
EndMP, CHILD -> Disconnect(0), SCAN -> EndScan, then the same.

Boot parameters the ARM7 normally writes: MAC at 0x027FFCF4 (OS_GetMacAddress `0x020D8550`),
allowed channels at 0x027FFCFA (bit n = channel n+1; WM_GetAllowedChannel `0x020DE860`).

## Implementation (2026-12-27)

- `runtime/src/wm7.c`: the service. Commands are answered at once (bit 15 of the buffer's apiid set);
  callback records go into a queue and are handed to the ARM9 one at a time through the FIFO (tag 10 +
  address), the next only after the ARM9 receive handler has set bit 15 of the last one's apiid. The
  record slot is the SDK's WM7 work buffer (record 0x100 + data 0x200) when that is below 0x04000000,
  else **0x023F0000** (ARM7 arena above the ARM9 arena end 0x023E0000). With a mod folder the game's
  WM buffers are in expansion RAM (seen on devices: system buffer 0x0C008C40), so the fallback is what
  runs there. Not 0x02380000: the ARM7 binary loads there, inside what becomes the ARM9 heap.
  Polled from `sched.c` `on_line` while `g_sasr_wm7_active` (records every 2 lines, network every 8).
  Writes the MAC (0x027FFCF4) and allowed channels 1/7/13 (0x027FFCFA) at boot.
- `runtime/src/net_udp.c`: non-blocking IPv4 UDP (Winsock / BSD), `sasr_net_ms`.
- Wire protocol (all little endian): header u32 "SRW1", u8 type, u8 0, u16 length, u32 sender session id.
  BEACON (ggid, tgid, parent MAC, attr, channel, period, pmax, cmax, maxEntry, children, user game
  info) every beacon period (100-1000 ms) to 255.255.255.255:port, to every `peer`, to recent probers
  and to connected children (a child turns it into BEACON_RECV indications: lobby updates).
  PROBE (a scanning child asks each `peer` for a beacon: VPNs carry no broadcasts). CONN_REQ (child MAC,
  tgid, nonce, ssid) every 250 ms, 4 s timeout -> CONN_ACK (result 0 / 11 no entry / 12 full, aid,
  parent MAC, sizes, nonce). DATA (aid, port, seq, payload): WM ports 8-15 reliable and in order
  (128-packet window, cumulative ACK, resend after 2x RTT + 30 ms, 50-600 ms), 0-7 sent once; data
  for a child that has not started MP yet is held, like WM's resent sequential ports. PING every 250
  ms idle, link lost after 8 s silence. DISC on leave. The send callback (0x81) is fired at once.
  The game itself sends almost everything on port 4 (unreliable) with its own sequence/ack scheme:
  0x38 = per-frame state (68 bytes: frame counter, state byte pair, kart position), 0x3A/0x3B =
  ping with VBlank counts (clock sync), 0x39 player list and 0x3C on port 12.
- Discovery socket: the fixed port (default 47652, `SO_REUSEADDR` so two instances share it on one
  PC), session socket: ephemeral. Beacons go out from the session socket, so replies go straight to it.
- Settings: `network.txt` in the game folder (Android: the folder with the ROM; created on first run):
  `mac = ` (made at random once; every device needs its own), `port = `, `peer = host[:port]` (one
  per line: the other devices' VPN addresses, Tailscale/ZeroTier/...). Host: `-netcfg FILE`,
  `-netpeer HOST[:PORT]` (repeatable), `-netport N`, `-netid N` (second instance on one PC: different
  MAC). Android: `debug.sasr.netpeer` (comma list, tests), `debug.sasr.netlock=0` (no Wi-Fi multicast
  lock), `debug.sasr.wm7trace=1|2` (log commands / records, 2 = every packet; host `SASR_WM7_TRACE`).
- Android: INTERNET, ACCESS_WIFI_STATE, CHANGE_WIFI_MULTICAST_STATE permissions; a Wi-Fi multicast
  lock while the service has sockets open. The lock's JNI calls run on the glue thread
  (`net_lock_poll`): calling JNI from the game thread killed the process with SIGSEGV on the Odin 3
  (no crash report), the game thread only records the wish (`g_sasr_net_power`).
- Found on the way, a general fix: the ARM7 counts VBlanks at 0x027FFC3C (OS_GetVBlankCount); the
  port never did, so the scripts' timers stood still (native `n11_2`, the "START IN 20" countdown of
  FE_Loading.smos: state 20 -> 21 -> 22). `sasr_arm7_vblank` increments it now. Single-player dumps
  are identical with and without it.

## Testing

- Host, two instances on one PC: the second one with `-netid 1`; both find each other through the
  shared discovery port (broadcast). Scripted route (save with license "A", no mods):
  `-input 7200:A,7400:A,7800:DOWN,7850:A,8000:DOWN,8050:A` (main menu -> MULTIPLAYER -> MULTI-CARD
  PLAY), host `8300:Y` (CREATE), client `8900:A` (join), both `9500:A,...` (ready, racers; client
  `9950:RIGHT` for another racer), the host picks mode and course, "START IN" counts down, both race;
  hold `A` in the race (gas: the karts sit at the line without it).
- Devices: `input -d 0 keyevent` on the AYN Thor (its second screen's launcher holds the input focus
  otherwise). Pad layout is Nintendo's: KEYCODE_BUTTON_B = DS A (confirm), BUTTON_A = DS B (back),
  BUTTON_X = DS Y (CREATE); gas in a race is R2. Back up the save first (license select writes it).

## Status (2026-12-27)

WORKS, host and devices. PC: two instances find, join, lobby, racer / mode / course select,
countdown, race (both karts move, each sees the other on track and minimap). Odin 3 (host) + AYN
Thor (client) over home Wi-Fi, both with mods (expansion RAM path): found, joined, client left the
lobby and came back (no crash: the old "crash when leaving a lobby" is gone with this service),
race (the client drove off), host quit from the pause menu -> client "COMMUNICATION ERROR" -> both
back in the Multiplayer menu, no crash. Multicast lock held on both.

Not done yet:
- 3 and 4 players (the game allows 4; RG Slide is on the same Wi-Fi; the other five devices had
  Wi-Fi off), the Shield (API 19, armeabi-v7a; built, not run), a VPN run (`peer` lines).
- Menus: MULTI-CARD PLAY needs no change. SINGLE-CARD PLAY (DS download play) and NINTENDO WFC
  do nothing useful here: hide or redirect them; an in-game field for peer addresses (now only
  network.txt) would help VPN play.
- Lag over the internet: the game's own frame sync was made for DS wireless (~ms); untested over a
  VPN with 30-100 ms latency.
