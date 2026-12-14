# Room Server Custom Firmware – Feature Description

Unofficial extension of the MeshCore **room server**, based on tag `room-server-v1.19.0`.
This document describes everything the custom firmware adds, from `custom.1` up to and including
`custom.7b` (version string `v1.19.0-custom.7b`).

For the complete list of additional CLI commands see [room_server_custom_cli.md](room_server_custom_cli.md).

> Use at your own risk. This is not an official MeshCore release. Back up your device
> (`get prv.key` via USB serial) before flashing. After flashing, clients have to log in to the room again.

---

## Supported hardware

| Hardware | Build environment | Status |
|---|---|---|
| RAK4631 (nRF52840 + SX1262) with RAK13800 Ethernet (W5100S) | `RAK_4631_room_server_ethernet_custom` | **tested**, all features |
| RAK4631 without Ethernet | `RAK_4631_room_server_custom` | all features except Ethernet, telnet CLI, web interface, static IP and NTP |
| Seeed XIAO nRF52840 + Wio-SX1262 kit | `Xiao_nrf52_room_server_custom` (branch `room-custom-v1.19.0-xiao`) | **untested pre-release**: compiles, not yet run on real hardware; no Ethernet |

Build example:

```
pio run -e RAK_4631_room_server_ethernet_custom -t create_uf2
```

All builds use an `*_extrafs` linker script: the application ends below `0xD4000`, and posts and the custom
settings live in a separate LittleFS region at `0xD4000–0xED000`. The internal file system of the official
firmware (identity, preferences, ACL) is not touched. On a XIAO the separate region usually has to be formatted
once with `room.format` after the first boot.

Resource use of the Ethernet build (custom.7b): RAM about 104.5 KB, flash about 581 KB of 712 KB.

---

## Overview

| Version | Topic |
|---|---|
| custom.1 | 256 persistent posts that survive reboots and power loss |
| custom.2 | Member register: aliases, own passwords, roles, blocking, chat commands, export, Ethernet CLI login |
| custom.3 | Repeater function, battery warning, clock correction on admin login |
| custom.4 | Ethernet: static IP, NTP, web interface (status, posts, members, settings, console) |
| custom.5 | Separate repeater identity (shown as a real repeater in the apps) |
| custom.6 | Remote administration via the repeater contact, more radio settings in the web interface, login diagnosis |
| custom.7 | Network-friendly synchronisation, traffic statistics, separate repeater advert intervals, configuration backup/restore |
| custom.7b | Web settings load reliably (one request for all values) |

---

## custom.1 – Persistent posts

The official room server keeps only 32 posts in RAM; they are lost on every reboot.

- Up to **256 posts** are stored in flash in a ring store (append-only segments, fixed records with sequence
  number and CRC32). When the store is full, the oldest post is overwritten.
- **Write-through:** a post is written to flash *before* the ACK goes back to the sender. A post that the sender
  sees as delivered survives a total power loss.
- Posts are restored on boot. The store is never formatted automatically; damaged records are skipped and counted.
- **Clock checkpoint:** the clock never starts behind the newest stored post, and the current time is saved
  every hour. This keeps the order of posts correct after a reboot without a real-time clock.
- Diagnosis and maintenance: `room.store`, `room.show`, `room.dump`, and the destructive commands
  `room.clear` and `room.format`, which need a one-time confirmation code (valid for 60 s).

## custom.2 – Members, own passwords, blocking, export

### Member register

A persistent register (`/room/members`, up to 64 entries, written atomically, CRC per entry) stores for each member:

- full public key, **alias** (server-side display name, max. 23 characters, unique), **device name**
  (taken automatically from the companion's advert),
- **role** (guest, read-only, read-write, admin), **blocked** flag,
- an optional **own password** (only stored as salted SHA-256, never in plain text),
- a flag "room password not accepted for this member",
- statistics: first seen, last activity, number of posts, last post.

On the first start after an upgrade, existing ACL entries and the authors of stored posts are imported
into the register (only free slots are used, nobody is removed).

### Login rules

The login packet of the official app is unchanged; the server only checks it differently:

1. **Blocked** members get no answer (like a wrong password). Their posts are dropped, they get no pushes,
   and an existing session ends immediately.
2. Admin password → admin.
3. The member's **own password** → the role stored in the register.
4. Room password → read-write, **unless** the member has an own password or the room password was switched off
   for this member. A role set by an admin is no longer upgraded by the room password
   (a read-only member stays read-only).
5. Blank password and already known → stored role (as before).
6. `allow.read.only on` → guest.

Further changes:

- Read-only members can no longer post.
- Members authorised by an admin (via `setperm` or `member.*`) are kept in the ACL across reboots.
  (In the official firmware a `setperm` role other than admin is lost on reboot.)
- Members are managed with the `member.*` commands; a member can be addressed by key prefix
  (at least 8 hex digits), alias or device name.

### Chat commands for members

Members type these as a normal room message in the official app. They are acknowledged but **not stored and
not distributed**; the answer goes privately to the sender only, as soon as the sender is fully synced.

| Command | Effect |
|---|---|
| `/help` | list of commands |
| `/name <name>` | set own alias (empty: remove); refused if an admin locked the alias |
| `/passwd <new>` | set an own password (1–15 characters); from then on the room password no longer works for this member |
| `/whoami` | show own alias, device name, role, number of posts, own password yes/no |
| `/resetpass <name> [new]` or `/<name> resetpass [new]` | **admins only:** without `[new]` remove the member's own password (room password works again), with `[new]` set a new one |

The answers of the chat commands are in German.

### Export

`export csv|json|txt` streams all stored posts (timestamp, UTC time, alias, device name, full author key, text)
via USB or the Ethernet CLI; the web interface offers the same as downloads.

### Ethernet CLI login (telnet, port 23)

- After connecting, `login <admin password>` is required before any command (including `eth.status`).
- After 3 failed attempts the connection is closed and Ethernet logins are locked for 30 s; each further series
  doubles the lock up to 15 minutes. The counter is shared with the web interface and is not reset by reconnecting.
- `logout`, automatic logout after 10 minutes of inactivity.
- Commands containing `prv.key` are always refused over Ethernet; the private key is only available via USB.
- USB serial needs no login (physical access).

### Clock checkpoint reset

`room.clock.reset` (with confirmation code) removes the saved clock checkpoint, e.g. if the clock was set
into the future by mistake. Timestamps of stored posts stay unchanged.

## custom.3 – Repeater, battery warning, clock correction

### Repeater function

- `set repeat on|off` works again in the room server (off by default). The room server then forwards packets
  like the official `simple_repeater`: flood and direct routing, hop limits, region check, loop detection
  (`set repeat on` switches `loop.detect` from `off` to `minimal`).
- A list of zero-hop neighbour repeaters is kept (`neighbors`, and the app request "neighbours" for admins).
- `room.repeat` shows status, forward and drop counters, queue and number of neighbours.

### Battery warning

- Li-ion/LiPo curve with 3.30 V = 0 % and 4.20 V = 100 %.
- One reading per minute, smoothed; three readings in a row below the threshold are needed.
  Readings below 2.5 V (no battery) are ignored.
- Below **50 %** and below **30 %** a warning is posted **once** to all members (text in German).
  It is re-armed after charging (≥ 60 % / ≥ 40 %). The state survives reboots.
- `room.batt` shows the voltage; the warning can be switched off or tested.

### Clock correction on admin login (custom.3b)

After a power-off or reflash the clock continues from the checkpoint and lags behind. When an admin logs in,
the clock is moved **forward** to the admin phone's time if it lags by more than 60 s (never backwards, so the
order of posts stays intact). `room.clock` shows the time and the last correction.

## custom.4 – Ethernet, NTP and web interface (RAK13800 only)

### Network configuration (custom.4a)

- Static IP or DHCP (`eth.ip`, `eth.dhcp`), stored with CRC; checked for plausibility (same subnet, no network
  or broadcast address). Changes take effect after a reboot; `eth.dhcp` via USB undoes a wrong static address.
- `eth.status` shows mode, IP, mask, gateway, DNS, MAC and link state; `eth.config` shows the saved values.
- **NTP:** non-blocking SNTP client, every 6 hours (DNS result cached for 24 h). The clock is only moved forward.
  Commands `ntp.set`, `ntp.on`, `ntp.off`, `ntp.sync`, `ntp.status`.

### Web interface (custom.4b / 4c)

HTTP on port 80, **LAN only – there is no HTTPS, do not expose it to the internet.**
The page texts are in German.

- **Login** with the admin password; shares the failure counter and lock with telnet.
- Sessions: 128-bit random cookie (HttpOnly, SameSite=Strict), 10 minutes idle timeout, CSRF token for every
  change, strict security headers (CSP, X-Frame-Options, no-store).
- **Status:** radio, battery, posts, post store, members, repeater, clock, Ethernet/NTP, sync and traffic
  statistics; refreshes every 15 s.
- **Posts:** list (newest first), send a server post to all members, export as CSV / JSON / TXT.
- **Members:** set alias and role, block/unblock, reset own password, remove (with confirmation), add by key.
- **Settings:** room server (name, owner info, room and read-only password, read-only access, location,
  advert intervals), radio (frequency, bandwidth, SF, CR, TX power, AF, RX gain, CAD, interference threshold,
  AGC reset interval), repeater (repeat, loop detection, flood limits, TX/RX delays, multi ACKs, path hash mode,
  repeater name, repeater advert intervals), network-friendly sync, admin password, battery warning, NTP,
  network, configuration backup/restore, reboot.
- **Console:** any CLI line, like telnet (`prv.key` refused).

## custom.5 – Separate repeater identity

- The repeater function gets its **own second identity** (`/_rptr.id`, created on the first boot).
  The room identity is never changed.
- While `repeat` is on, the device sends **REPEATER adverts** 2 s after the room advert, uses the repeater key
  for the forwarding hash and answers node discovery like `simple_repeater`. In the apps it shows up as a
  separate repeater contact next to the room.
- Default name: room name + ` RPT` (changeable with `set repeater.name`).
- Commands: `repeater.info`, `get/set repeater.name`, `get repeater.key`, `repeater.advert`, `discover.neighbors`.

## custom.6 – Remote admin via the repeater contact, radio settings, login diagnosis

- **Remote admin (custom.6):** the repeater contact can be managed in the app like an official repeater:
  login (admin password = admin, room or read-only password = status only), status (RepeaterStats layout),
  telemetry, access list, neighbours, owner info, CLI. Anonymous requests (regions, owner, basic) are answered
  with a rate limit (4 per 3 minutes). Up to 4 repeater sessions at a time (RAM only).
  The CLI runs as the room; commands containing `prv.key` are refused via the repeater contact.
- **Radio settings in the web interface (custom.6b):** RX gain, CAD, interference threshold, AGC reset interval.
- **Login diagnosis (custom.6c):** `room.logins` lists the last 8 login attempts, including refused ones, to tell
  radio problems from password or role problems.

## custom.7 – Network-friendly synchronisation

The official room server sends a new contact *all* stored posts after login, one by one, often flooded through
the whole mesh. With 256 stored posts this costs minutes of airtime per login. custom.7 limits this.

### Settings (CLI `get`/`set` and web interface, stored in `/room/sync`)

| Setting | Range | Default | Meaning |
|---|---|---|---|
| `room.store.max` | 1–256 | 256 | number of stored posts; a reduction that deletes posts needs a confirmation code |
| `room.hist.first` | 0–32 | 5 | posts sent as history on a first login |
| `room.hist.relogin` | 0–32 | 10 | catch-up posts on a re-login |
| `room.hist.path` | `direct` / `flood` | `direct` | `direct`: history only over a known direct path, never flooded; `flood`: may flood like the official firmware |

### Built-in rules (not configurable)

- History is sent only when the outgoing queue is empty, with low priority, and to **one client at a time**.
- Gap between history posts at least 3 s and at least 3× the airtime of the last one.
- History airtime is limited to **36 s per hour** (1 % of the time); the overall duty-cycle budget must be at
  least half full.
- 2 attempts per history post; after 2 failed posts the rest of the history of this session is skipped.
- In `direct` mode at most 2 small path discoveries per session; without a path the history is skipped.
- What a client has acknowledged is **never sent again** (repeated logins, reboots). Skipped posts are counted,
  never reported as delivered. Repeated logins within 10 minutes do not restart retries or discoveries.
- **Late ACKs** are recognised: the post counts as delivered, and the repeater identity does not forward the ACK.
- New (live) posts are delivered as before.
- The packet format, ACKs and login answer are unchanged; official apps notice no difference except that less
  history arrives.

### Statistics

- `room.sync`: settings and history counters.
- `room.traffic`: direct / flood / failed / airtime, separately for the room server, its history, the repeater
  identity and forwarded packets. Also shown on the web status page. Counters start at 0 after each reboot.

### Separate advert intervals of the repeater identity

`set rpt.advert.interval <60–240 | 0 | room>` (minutes, zero-hop) and
`set rpt.flood.advert.interval <3–168 | 0 | room>` (hours, flood). Default `room`: the repeater advert follows
the room advert as before. `0` switches the respective advert off; with both 0 the repeater does not answer
discovery either (hidden node).

### Configuration backup and restore

- `config.backup` (USB/telnet) or the web download (`room-config.txt`) writes readable CLI lines
  (`set name …`, `set radio …`, `set room.hist.first …`).
- **Not included:** private keys, admin / room / read-only passwords, member passwords, the Ethernet address
  (only as a comment), regions. Members and posts are data, not configuration (use the export for them).
- **Restore** via the web interface: each line is checked on the device against a whitelist (`set` with known keys,
  `room.batt warn on|off`, `ntp.set`). Everything else (`password`, `prv.key`, `erase`, `reboot`, `room.clear`, …)
  is refused. Radio parameters take effect after a reboot.

## custom.7b – Reliable web settings

The settings tab used to open one HTTP connection per field (about 35). The W5100S has only 4 sockets, so most
fields could stay empty. Now one request (`/api/settings`) returns all values, single requests are retried, and
one failed field no longer stops the others.

---

## Notes

- Changing radio parameters takes effect after a reboot. Wrong values disconnect the device from the mesh.
- Some texts generated by the device are in German: chat command answers, battery warning posts,
  the result words of `room.logins` and the web interface.
- Files in the separate flash region: `/room/members`, `/room/sync`, `/room/batt`, `/room/net`, `/room/rpt`,
  `/room/rptadv` plus the post segments. The repeater key is in `/_rptr.id` in the internal file system.
