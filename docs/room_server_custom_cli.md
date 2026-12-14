# Room Server Custom Firmware – Additional CLI Commands

All CLI commands that the custom room server firmware (`v1.19.0-custom.7b`) adds to the official MeshCore room
server CLI. The official commands (`get`/`set` for name, radio, passwords, `time`, `clock sync`, `neighbors`,
`reboot`, …) keep working as documented in [cli_commands.md](cli_commands.md).

Feature description: [room_server_custom.md](room_server_custom.md).

## Where commands can be used

| Channel | Login | Notes |
|---|---|---|
| USB serial | none | all commands |
| Telnet (Ethernet build, port 23) | `login <admin password>` | everything except commands containing `prv.key` |
| Web console (Ethernet build, port 80) | admin password | same as telnet |
| LoRa admin CLI via the room contact (app) | admin | multi-line output commands (marked **USB/Telnet**) are refused |
| LoRa admin CLI via the repeater contact (app) | admin | same as room contact; commands containing `prv.key` refused |

**Confirmation codes:** destructive commands first answer with a warning and a 4-digit one-time code, e.g.
`WARN: deletes ALL stored posts (RAM+flash). Confirm in 60s: room.clear 4711`. Repeat the command with the code
within 60 s. A wrong or expired code changes nothing, and each code is valid only once.

**Member reference `<member>`:** a key prefix of at least 8 hex digits, the alias, or the device name.

---

## Posts (custom.1, custom.7)

| Command | Description |
|---|---|
| `room.store` | State of the post store: `store=` state, `posts=` used/max, sequence number, pending writes, recovered / CRC errors / stale records, writes and write errors, last/max write time (ms), file system usage |
| `room.show [n]` | Show stored post number `n` (1 = newest, default 1, range 1–256) with date, author key prefix and text |
| `room.dump` | **USB/Telnet.** List all stored posts, one line each: `timestamp;date time;author key;text` |
| `room.clear` → `room.clear <code>` | Delete **all** stored posts (RAM and flash). Needs a confirmation code |
| `room.format` → `room.format <code>` | Erase and reformat the post store region `0xD4000–0xED000` (not identity/config). Posts still in RAM and the member register are written back. Needs a confirmation code |
| `get room.store.max` / `set room.store.max <1-256>` | Number of stored posts. Default `256`. A value below the current number of posts deletes the oldest ones and needs a confirmation code (`set room.store.max <n> <code>`) |
| `export csv` / `export json` / `export txt` | **USB/Telnet.** Export all posts with timestamp, UTC time, alias, device name, full author key and text |

## Network-friendly sync (custom.7)

| Command | Description |
|---|---|
| `get room.hist.first` / `set room.hist.first <0-32>` | Posts sent as history on a first login. Default `5` |
| `get room.hist.relogin` / `set room.hist.relogin <0-32>` | Catch-up posts on a re-login. Default `10` |
| `get room.hist.path` / `set room.hist.path direct\|flood` | Path for history posts. `direct` (default): only over a known direct path, never flooded. `flood`: flooding allowed like the official firmware |
| `room.sync` | One line: stored/max posts, sync settings, history counters (sent, acknowledged, retries, skipped, path discoveries, late ACKs) and free history airtime budget |
| `room.traffic` | Packets direct / flood / failed and airtime, separately for room server, history, repeater identity and forwarded packets, plus push counters. Multi-line on USB/Telnet, one short line over LoRa (`R` room, `H` history, `P` repeater identity, `W` forwarded) |
| `config.backup` | **USB/Telnet.** Print the configuration as CLI lines (no keys, no passwords). Restore via the web interface |

## Members (custom.2)

| Command | Description |
|---|---|
| `member.list` | **USB/Telnet.** All members: key prefix, alias, device name, effective role, flags, posts, last/first activity, sync state. Flags: `B` blocked, `X` set by admin, `P` own password, `N` room password refused, `L` alias locked |
| `member.show <member>` | Details of one member |
| `member.add <64-hex pubkey> [role]` | Add and authorise a member. Role `1` read-only, `2` read-write (default), `3` admin |
| `member.alias <member> <alias>` | Set the alias (1–23 characters, unique, none of `, ; " \ < > &`). An alias set by an admin is locked against `/name` |
| `member.alias <member>` | Remove the alias (the member may use `/name` again) |
| `member.role <member> <0-3>` | Set the role: `0` guest, `1` read-only, `2` read-write, `3` admin. The last admin cannot be demoted |
| `member.block <member>` | Block: no login, no posts, no pushes; an open session ends immediately. Not possible for admins |
| `member.unblock <member>` | Unblock |
| `member.passwd <member> <password>` | Set an own password (max. 15 characters). From then on the room password is refused for this member |
| `member.passwd <member>` | Remove the own password (room password is allowed again) |
| `member.shared <member> on\|off` | Allow (`on`) or refuse (`off`) the room password for this member |
| `member.remove <member>` → `member.remove <member> <code>` | Remove the member from the register and the ACL (posts stay). Needs a confirmation code. Not possible for admins |

Official `setperm <pubkey> <perms>` now also updates the member register, so the role survives a reboot.

### Chat commands (typed as a room message in the app)

| Command | Who | Description |
|---|---|---|
| `/help` | all | List of commands |
| `/name <name>` | all | Set own alias; `/name` without a name removes it |
| `/passwd <new>` | all | Set an own password (1–15 characters) |
| `/whoami` | all | Show own alias, device name, role, posts, own password yes/no |
| `/resetpass <member> [new]` or `/<member> resetpass [new]` | admins | Without `[new]`: remove the member's own password. With `[new]`: set a new own password |

Chat commands are not stored or distributed; the answer (in German) goes privately to the sender.

## Clock (custom.1–custom.4)

| Command | Description |
|---|---|
| `room.clock` | Current time (UTC) and the last automatic correction by admin login and NTP |
| `room.clock.reset` → `room.clock.reset <code>` | Remove the saved clock checkpoint (post timestamps stay). Then set the clock with `time` or `clock sync`. Needs a confirmation code |

## Repeater (custom.3, custom.5, custom.7)

| Command | Description |
|---|---|
| `set repeat on` / `set repeat off` | Switch forwarding on or off. Default off. `on` also sets `loop.detect` from `off` to `minimal` |
| `room.repeat` | Repeat status, loop detection, forwarded packets, dropped packets (off / hops / region / loop), queue, number of neighbours |
| `repeater.info` | Repeater name, repeater hash, room hash, adverts on/off |
| `get repeater.name` / `set repeater.name <name>` | Name of the repeater identity (max. 31 characters). Default: room name + ` RPT`; `set repeater.name default` restores it. Sent with the next advert |
| `get repeater.key` | Public key of the repeater identity |
| `repeater.advert` | Send a repeater advert now (only with repeat on) |
| `discover.neighbors` | Send a node discovery request with the repeater identity (official repeater syntax) |
| `get rpt.advert.interval` / `set rpt.advert.interval <60-240\|0\|room>` | Zero-hop advert interval of the repeater identity in minutes. `0` = off, `room` (default) = follow the room advert |
| `get rpt.flood.advert.interval` / `set rpt.flood.advert.interval <3-168\|0\|room>` | Flood advert interval of the repeater identity in hours. `0` = off, `room` (default) = follow the room advert. Both `0`: hidden, no discovery answers |

## Battery (custom.3)

| Command | Description |
|---|---|
| `room.batt` | Current voltage and percentage, smoothed average (`n/a` in the first 2 minutes), last warning level, warning on/off |
| `room.batt warn on` / `room.batt warn off` | Switch the battery warning posts (below 50 % and 30 %) on or off. Default on |
| `room.batt test` | Post a test warning to all members |

## Diagnosis (custom.6c)

| Command | Description |
|---|---|
| `room.logins` | Last 8 login attempts, newest first: key prefix, minutes ago, result, route (`F` flood with hop count / `D` direct), SNR. Results (German): `ok`, `falsches-pw` (wrong password), `gesperrt` (blocked), `replay`, `acl-voll` (ACL full) |

## Ethernet and NTP (custom.4, Ethernet build only)

| Command | Description |
|---|---|
| `login <admin password>` | **Telnet only.** Log in. 3 failures lock telnet and web logins for 30 s, doubling up to 15 min |
| `logout` | **Telnet only.** Log out and close the connection (automatic after 10 min idle) |
| `eth.status` | Current mode, IP, mask, gateway, DNS, MAC and link state |
| `eth.config` | Saved network settings and NTP settings |
| `eth.ip <ip> <mask> <gateway> [dns]` | Save a static IP (DNS defaults to the gateway). Active after reboot |
| `eth.dhcp` | Switch back to DHCP (default). Active after reboot |
| `ntp.set <host or ip>` | NTP server. Default `pool.ntp.org` |
| `ntp.on` / `ntp.off` | Switch the NTP time sync (every 6 hours; the clock is only moved forward) |
| `ntp.sync` | Start an NTP query now |
| `ntp.status` | NTP on/off, host, time since the last successful sync, last result |

## Configuration restore whitelist (custom.7)

A restore (web interface) accepts only these lines:

- `set <key> <value>` for: `name`, `owner.info`, `lat`, `lon`, `advert.loc`, `advert.interval`,
  `flood.advert.interval`, `allow.read.only`, `tx`, `af`, `radio.rxgain`, `cad`, `int.thresh`,
  `agc.reset.interval`, `repeat`, `repeater.name`, `loop.detect`, `flood.max`, `flood.max.unscoped`,
  `flood.max.advert`, `txdelay`, `direct.txdelay`, `rxdelay`, `multi.acks`, `path.hash.mode`,
  `rpt.advert.interval`, `rpt.flood.advert.interval`, `room.store.max`, `room.hist.first`,
  `room.hist.relogin`, `room.hist.path`, `radio`
- `room.batt warn on|off`
- `ntp.set <host>`
