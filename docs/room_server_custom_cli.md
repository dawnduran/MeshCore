# Room Server Custom Firmware – Additional Commands

Commands added by the custom firmware. All official MeshCore commands still work
([official list](cli_commands.md)). Back to the [overview](../README-room-custom.md).

**Good to know**
- Commands marked 🖥️ only work via USB or telnet/web console (long output), not via the app.
- Commands marked 🔒 ask for a 4-digit code first. Repeat the command with the code within 60 seconds.
- `<member>` = the member's name, device name, or the first 8 characters of their key.

## Commands up to custom.6c

### Posts

| Command | What it does |
|---|---|
| `room.store` | Shows how many posts are stored |
| `room.show [n]` | Shows post number n (1 = newest) |
| `room.dump` 🖥️ | Lists all posts |
| `export csv` / `json` / `txt` 🖥️ | Exports all posts |
| `room.clear` 🔒 | Deletes all posts |
| `room.format` 🔒 | Formats the post storage (only if it is damaged or new) |

### Members

| Command | What it does |
|---|---|
| `member.list` 🖥️ | Lists all members |
| `member.show <member>` | Shows one member |
| `member.add <key> [1-3]` | Adds a member (1 read-only, 2 read-write = default, 3 admin) |
| `member.alias <member> <name>` | Sets the name (empty = remove) |
| `member.role <member> <0-3>` | Sets the role (0 guest, 1 read-only, 2 read-write, 3 admin) |
| `member.block <member>` / `member.unblock <member>` | Blocks / unblocks a member |
| `member.passwd <member> <password>` | Sets an own password (max. 15 characters; empty = remove) |
| `member.shared <member> on\|off` | Allows or refuses the shared room password for this member |
| `member.remove <member>` 🔒 | Removes a member (posts stay) |

**Chat commands** (members type them in the room chat in the app; the answer is private and in German)

| Command | What it does |
|---|---|
| `/help` | Shows the commands |
| `/name <name>` | Sets your own name |
| `/passwd <new>` | Sets your own password |
| `/whoami` | Shows your own data |
| `/resetpass <member> [new]` | Admins only: removes or resets a member's password |

### Repeater

| Command | What it does |
|---|---|
| `set repeat on` / `off` | Switches forwarding on / off (default: off) |
| `room.repeat` | Shows forwarding status and counters |
| `repeater.info` | Shows name and ID of the repeater |
| `get repeater.name` / `set repeater.name <name>` | Repeater name (default: room name + " RPT") |
| `get repeater.key` | Shows the repeater's public key |
| `repeater.advert` | Sends a repeater advert now |
| `discover.neighbors` | Searches for nearby repeaters |

### Battery and clock

| Command | What it does |
|---|---|
| `room.batt` | Shows battery voltage and percent |
| `room.batt warn on` / `off` | Battery warning on / off (default: on) |
| `room.batt test` | Posts a test warning |
| `room.clock` | Shows the time and the last correction |
| `room.clock.reset` 🔒 | Removes the saved time (if the clock is wrong) |

### Ethernet (RAK13800 only)

| Command | What it does |
|---|---|
| `login <admin password>` / `logout` | Telnet login / logout |
| `eth.status` | Shows IP address, MAC and cable status |
| `eth.config` | Shows the saved network settings |
| `eth.ip <ip> <mask> <gateway> [dns]` | Sets a fixed IP address (after reboot) |
| `eth.dhcp` | Back to automatic IP address (default, after reboot) |
| `ntp.set <server>` | Sets the time server (default: `pool.ntp.org`) |
| `ntp.on` / `ntp.off` | Time sync on / off |
| `ntp.sync` / `ntp.status` | Syncs the time now / shows the result |

### Diagnosis

| Command | What it does |
|---|---|
| `room.logins` | Shows the last 8 login attempts, also failed ones |

## New in custom.7b

| Command | Default | What it does |
|---|---|---|
| `set room.store.max <1-256>` | 256 | How many posts are stored. Smaller than now = 🔒 |
| `set room.hist.first <0-32>` | 5 | Old posts a **new** member gets |
| `set room.hist.relogin <0-32>` | 10 | Missed posts a **returning** member gets at most |
| `set room.hist.path direct\|flood` | direct | `direct` = old posts only over a known route (saves airtime). `flood` = like the official firmware |
| `room.sync` | – | Shows these settings and how many old posts were sent |
| `room.traffic` | – | Radio statistics: room server, old posts, repeater, forwarded |
| `set rpt.advert.interval <60-240\|0\|room>` | room | Repeater advert in minutes. `0` = off, `room` = same as the room |
| `set rpt.flood.advert.interval <3-168\|0\|room>` | room | Repeater flood advert in hours. `0` = off, `room` = same as the room |
| `config.backup` 🖥️ | – | Prints all settings as text (no keys, no passwords) |

All `set …` values above can also be read with `get …`.
