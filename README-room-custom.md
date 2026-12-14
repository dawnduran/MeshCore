# Room server custom firmware (MeshCore v1.19.0, RAK4631)

Unofficial extension of the MeshCore **room server** for the RAK4631 (nRF52840, SX1262), optionally with the
RAK13800 Ethernet module (W5100S). Based on tag `room-server-v1.19.0`. All changes are in
`examples/simple_room_server`, a few helpers in `src/helpers`, two small virtual hooks in `src/Mesh.h/.cpp`
(default behaviour unchanged for all other firmwares) and two build environments in `variants/rak4631/platformio.ini`.

> Use at your own risk. This is not an official MeshCore release. Back up your device before flashing.

**Documentation:** full feature description in [docs/room_server_custom.md](docs/room_server_custom.md),
all additional CLI commands in [docs/room_server_custom_cli.md](docs/room_server_custom_cli.md).

## Build environments

| Environment | Content |
|---|---|
| `RAK_4631_room_server_ethernet_custom` | everything below, incl. Ethernet CLI and web interface |
| `RAK_4631_room_server_custom` | the same without Ethernet |

Both use the `*_extrafs` linker script: the application ends below 0xD4000, posts and settings live in a separate
LittleFS at 0xD4000–0xED000. The internal file system (identity, prefs, ACL) is untouched.

```
pio run -e RAK_4631_room_server_ethernet_custom -t create_uf2
```

## Features

**Posts (custom.1)**
- 256 posts stored persistently (ring store, written before the ACK), survive reboots and reflashes.
- `room.store`, `room.show <n>`, `room.dump`; destructive `room.clear` / `room.format` need a confirmation.

**Members (custom.2)**
- Member register with alias, device name, role, own password (salted SHA-256), blocking, "room password not accepted".
- `member.list|show|add|alias|role|block|unblock|passwd|shared|remove`, export as CSV/JSON/text.
- Chat commands for members: `/help`, `/name`, `/passwd`, `/whoami` (private replies), admin `/resetpass`.

**Repeater (custom.3, custom.5, custom.6)**
- Forwards packets like `simple_repeater` (flood/direct, region check, loop detection, hop limits, neighbours).
- Own second identity for the repeater (`/_rptr.id`, created on first boot; the room identity is never changed):
  REPEATER adverts, forwarding hash, node discovery (`discover.neighbors`), shown as a repeater in the apps.
- Remote admin via the repeater contact: login, status (RepeaterStats), neighbours, telemetry, owner info,
  anonymous regions/owner/basic requests, CLI (commands on `prv.key` are refused there).
- `set repeat on|off`, `room.repeat`, `repeater.info`, `get/set repeater.name`, `get repeater.key`, `repeater.advert`.

**Battery and clock (custom.3)**
- Battery warning posted to all members below 50 % and below 30 % (3.30 V = empty), `room.batt [warn on|off|test]`.
- An admin login moves a lagging clock forward (never back).

**Ethernet (custom.4, RAK13800)**
- Telnet CLI with admin login, static IP or DHCP (`eth.ip`, `eth.dhcp`, `eth.config`, `eth.status`), NTP (`ntp.*`).
- Web interface (HTTP, LAN only): status, posts, members, settings for room server, radio and repeater, console,
  export. Login with the admin password, sessions with CSRF protection. There is no HTTPS: do not expose it to the internet.

**Diagnosis (custom.6c)**
- `room.logins`: the last 8 login attempts incl. refused ones (key prefix, age, result, route, hops, SNR).

**Network-friendly sync (custom.7)**
- Only three new settings (CLI `get/set`, web interface, stored in `/room/sync`):
  `room.store.max` 1–256 (default 256; a reduction that deletes posts needs a confirmation),
  `room.hist.first` 0–32 (posts for a first login, default 5), `room.hist.relogin` 0–32 (catch-up on a re-login, default 10).
- History path option `room.hist.path direct|flood` (default `direct`): history only over a known direct path,
  at most 2 small path discoveries per session, never flooded; `flood` allows flooding like the official firmware.
- Built in, not configurable: history has a low queue priority and only goes out when the queue is empty,
  one history transfer at a time for all clients, gap ≥ 3 s / 3× airtime, history airtime ≤ 1 % of the time
  (36 s per hour), duty-cycle budget must be at least half full, 2 attempts per history post, give-up after
  2 failed posts. What a client acknowledged is never sent again (repeated logins, reboots). Late ACKs are
  recognised and not forwarded by the repeater identity. Skipped posts are counted, never reported as delivered.
- `room.sync` (settings and counters), `room.traffic` (direct / flood / failed / airtime for room server,
  history, repeater identity and forwarded packets separately), also in the web status.
- Separate advert intervals for the repeater identity: `set rpt.advert.interval <60-240|0|room>`,
  `set rpt.flood.advert.interval <3-168|0|room>` (default `room` = same as the room server, as before).
- Configuration backup and restore without keys and passwords: `config.backup` (USB/Telnet), web: download and
  restore (only whitelisted `set` lines are accepted).

## XIAO nRF52840 + Wio-SX1262 (untested on hardware)

Env `Xiao_nrf52_room_server_custom` (in `variants/xiao_nrf52/platformio.ini`) builds the same features as
`RAK_4631_room_server_custom` for the Seeed XIAO nRF52840 with the Wio-SX1262 kit. **It compiles, but nobody has
run it on real hardware yet.** Feedback welcome.

- No Ethernet: no web interface, telnet CLI, static IP or NTP. Manage the room via the app and USB serial CLI.
- SoftDevice S140 7.3.0 (`nrf52840_s140_v7_extrafs.ld`): use this UF2 on the XIAO, the RAK4631 UF2 does not run there.
- Post store in the same internal flash region 0xD4000-0xED000; on first boot it probably needs `room.format`.
- Battery warning reads VBAT via the XIAO divider; on USB power without a battery use `room.batt warn off`.
- Pins come from the upstream `Xiao_nrf52` variant (Wio-SX1262 kit for XIAO); hand-wired modules may differ.

```
pio run -e Xiao_nrf52_room_server_custom -t create_uf2
```

## Notes

- After flashing, clients have to log in to the room again.
- Changing radio parameters takes effect after a reboot. Wrong values disconnect the device from the mesh.
- Resource use (Ethernet build, custom.7): RAM about 104.5 KB, flash about 581 KB of 712 KB.
