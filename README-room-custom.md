# MeshCore Room Server – Custom Firmware

Unofficial extension of the MeshCore **room server** (based on `room-server-v1.19.0`).
Current version: **v1.19.0-custom.8**.

- **Download:** [Releases](https://github.com/dawnduran/MeshCore/releases)
- **All commands:** [CLI command list](docs/room_server_custom_cli.md)

> Use at your own risk. This is not an official MeshCore release.
> Back up your device (`get prv.key` via USB) before flashing. After flashing, clients have to log in to the room again.

## Hardware

| Device | Status |
|---|---|
| RAK4631 + RAK13800 Ethernet | ✅ tested – all features |
| RAK4631 without Ethernet | works – no web interface, telnet, static IP or NTP |
| Seeed XIAO nRF52840 + Wio-SX1262 | ⚠️ untested pre-release – no Ethernet |

## Features (up to custom.6c)

**Posts**
- Stores **256 posts** instead of 32. They survive reboots and power loss.
- A post is saved before the sender gets the "delivered" confirmation.

**Members**
- Member list with name, device, role and post count.
- Members can get their **own password**. The shared room password can be switched off per member.
- **Block** members: no login, no posts.
- Members can type commands in the app chat: `/name`, `/passwd`, `/whoami`, `/help`. Admins: `/resetpass`.
- Export all posts as CSV, JSON or text.

**Repeater**
- The room server can **forward packets like a repeater** (`set repeat on`).
- It has its **own repeater identity** and shows up as a separate repeater in the apps.
- The repeater can be managed remotely in the app like an official repeater.

**Battery and clock**
- Posts a **battery warning** to all members below 50 % and below 30 %.
- The clock is corrected automatically on admin login and via NTP (only forward, never back).

**Ethernet (RAK13800)**
- **Web interface** in your LAN: status, posts, members, settings, console. Login with the admin password.
- Telnet console with login.
- Static IP or DHCP, time sync via NTP.
- No HTTPS: keep it inside your home network.

**Diagnosis**
- `room.logins` shows the last 8 login attempts, also failed ones.

## What's new in custom.7b

**Less radio traffic when members log in**
- Before: a new member got *all* stored posts (up to 256), often flooded through the whole mesh.
- Now: a new member gets only the **newest 5 posts**, a returning member at most **10** missed posts.
- Old posts are sent only over a known direct route, slowly, one member at a time, and with a time limit
  (max. 36 s radio time per hour). New messages are delivered as before.
- Posts a member has already received are never sent again.
- All values can be changed (CLI and web interface).

**More overview**
- Radio statistics, split by room server, old posts, repeater and forwarded packets (`room.traffic`).

**Repeater adverts**
- The repeater can send its adverts at its own interval, or not at all.

**Backup**
- Save and restore the settings as a text file (web interface or `config.backup`).
  Keys and passwords are never included.

**Fix**
- The settings page of the web interface now loads reliably.

## Notes

- Changed radio settings take effect after a reboot. Wrong values disconnect the device from the mesh.
- Some texts from the device are in German (web interface, chat answers, battery warning).
- XIAO: on first start run `room.format`. Without a battery, switch off the warning with `room.batt warn off`.

## Build

## What's new in custom.8

Security fixes based on community feedback (thanks to marcelverdult).

**Repeater access**
- Only the **admin** can log in at the repeater contact.
- The room password no longer opens the repeater (status, battery, neighbours).

**Member list protection**
- Guests (no own password) are still shown in the member list.
- At most **10 new entries per hour**, so nobody can fill the list with a script.
- When the list is full, the oldest inactive guest is replaced. **Members with their own password are never removed.**

**Clock protection**
- The device only accepts NTP answers to its own requests. Fake time packets from the LAN are ignored.

| Device | Environment |
|---|---|
| RAK4631 + Ethernet | `RAK_4631_room_server_ethernet_custom` |
| RAK4631 | `RAK_4631_room_server_custom` |
| XIAO (branch `room-custom-v1.19.0-xiao`) | `Xiao_nrf52_room_server_custom` |

```
pio run -e RAK_4631_room_server_ethernet_custom -t create_uf2
```
