# Local test server

To test the online path without touching any real or revival server, run the
open-source **mgops** server (SaveMGO's MGO1 server, GPL-3.0) on this PC, plus
two small helpers from `tools/`. Everything listens on **127.0.0.1 only**, and
the runtime is started with `--resolve "*=127.0.0.1"` so every hostname the game
looks up points here.

| Part | Listens on | What it answers |
|---|---|---|
| MariaDB 11.4 (portable zip) | 127.0.0.1:3306 | mgops' database (`mgops.sql`) |
| mgops `GameServer` (Java) | 127.0.0.1:5731 | gate / account / lobby (one dispatcher handles all three; lobby id 12 "REX (NTSC-U)") |
| `tools/stun_server.py` | UDP 127.0.0.1:3478 (+3479) | "Checking UDP port..." (classic STUN binding requests; mgops has no STUN part) |
| `tools/mgo_web.py` | 127.0.0.1:80 | the web scripts from mgops' `web.zip` (account register / change password / delete, policy text), without PHP |

All of it lives in the git-ignored `server/` folder:

```
server/
  mgops/        clone of github.com/curi0us/mgops (compiled into mgops/bin)
  mariadb/      MariaDB 11.4.14 winx64 zip, extracted
  data/         database files + my.ini
  web/          web.zip extracted (policy.txt is served)
  tmp/          Java's Unix-socket temp folder
  db.pw, mgops.pw  generated database passwords (root / mgops user)
  *.log
```

## Setup notes (what was needed)

- **Database init:** `mariadb-install-db.exe --datadir=server/data --password=<root>`;
  `my.ini` gets `bind-address=127.0.0.1`, `skip-name-resolve` and
  **`old-mode=UTF8_IS_UTF8MB3,NO_NULL_COLLATION_IDS`**. mgops bundles
  Connector/J 5.1.25 (2013), which throws a NullPointerException in
  `buildCollationMapping` on MariaDB 11's collation list (rows with NULL ids);
  that old-mode flag makes the server list ids again.
- Database `mgops` (utf8), user `mgops@127.0.0.1`, schema from `mgops.sql`,
  then `UPDATE lobbies SET ip='127.0.0.1'`.
- **mgops:** compile with the project JDK:
  `javac -encoding ISO-8859-1 -classpath "lib/*" -d bin @sources_list.txt`.
  `mgo1.config` (written by hand so it doesn't prompt): `DB_URL=jdbc:mysql://127.0.0.1:3306/mgops`,
  `DB_USER`, `DB_PASS`, `DB_POOL=4`, `DNS=no`, `LOBBIES=12`.
- **Local patch (My Stats):** `PacketHandler` case `0x4102` answers with the session's own
  profile and stats records, relabelled `0x4101`→`0x4103` and `0x4104`→`0x4105`. The game
  waits for both (see `docs/KMSG_COMMANDS.md`); upstream sends a 24-byte `0x4103` only and the
  game ends with error 1201 and then 800 (disconnected).
- **Local patch:** `Globals.sendEvent` returns at once. Upstream it sends a
  notice ("X just hosted / joined a game", with the display name) to an external
  SaveMGO site; a local test server must not.
- **Java NIO on this PC** fails to open a selector ("Unable to establish loopback
  connection", Unix-domain socket in the default temp folder). Run with
  `-Djdk.net.unixdomain.tmpdir=E:/mgo1-pc/server/tmp`.

## Starting it

One command starts whatever isn't running yet (hidden, logs in `server/`) and then the
game in a live window:

```
tools\play_local.cmd -Iso "<path to the disc 2 ISO>"
```

(The `.cmd` wrapper runs the PowerShell script with `-ExecutionPolicy Bypass`; starting
`.\tools\play_local.ps1` directly fails when script execution is disabled on the PC.)

(`-Iso` can be left out when the `MGO_ISO` environment variable holds the path; `-NoGame`
starts only the servers.) The servers keep running after the game closes. By hand:

```
server/mariadb/bin/mysqld.exe --defaults-file=E:/mgo1-pc/server/data/my.ini --console
cd server/mgops && ../../jdk/bin/java -Djdk.net.unixdomain.tmpdir=E:/mgo1-pc/server/tmp -cp "bin;lib/*" com.savemgo.mgo1.GameServer
python -I tools/stun_server.py
python -I tools/mgo_web.py --mariadb server/mariadb/bin/mariadb.exe --password-file server/mgops.pw
```

Then the game:

```
runtime/build/mgo1-run.exe disc/MGS3_N.unpacked.bin --iso <disc 2 ISO> --quiet --window \
    --resolve "*=127.0.0.1" --web-base http://127.0.0.1/us/mgs3/
```

With `--window` you play with the keyboard (see `runtime/README.md`; circle = L, cross = K)
and type on the game's on-screen keyboard; `--pad <script>` replays scripted presses instead
(or as well). `--server local` is a shorthand for those two options.

## Switching to the live servers

`--server live` (or `MGO_SERVER=live`, or `tools\play_local.cmd -Server live`, which then
starts nothing locally) connects to SaveMGO's live servers instead. It does what their
PCSX2 cheat does: DNAS skipped and plain KMsg payloads (both already mgo1-run's defaults)
and the web base `http://savemgo.com/us/mgs3/`. The game downloads its online config
there, which still names Konami's old gateway and STUN hosts (`mgs3sgate02` / `mgs3sstun`
`.konamionline.com`). Those no longer exist in public DNS: a PS2 or PCSX2 player reaches them
through the DNS server in the PS2's network settings, which the revival service answers.
Give mgo1-run that same server with `--dns <server>` (or `MGO_DNS`, or `-Dns` for
play_local): names this PC's DNS can't find are asked there (a plain A query, cached).
Without it the game stops at "Checking UDP port" (UDP error 518:1024). Keep the address in
the environment variable or the command line, not in the repository. Hosting a room may need the game's UDP port (5730) reachable from outside:
forward it on the router, or allow the game's own UPnP with `-Extra --allow-upnp`.

## Joining from PCSX2 too

Inside PCSX2, 127.0.0.1 is the PS2's own loopback: the emulated console has to reach
the servers at this PC's **LAN address**. PCSX2's "Sockets" network mode opens host
sockets to whatever address the game uses.

1. Restart the servers on the LAN address (mgops listens on, and hands clients, the
   lobby address from its database, which the script sets):
   `tools\play_local.cmd -Stop`, then `tools\play_local.cmd -Address lan` (the game
   window starts too, pointed at the same address). The servers can then be reached
   from your local network; if Windows asks about Java or Python, allow private
   networks only.
2. `python -I tools\make_pnach.py` writes `disc\pcsx2\SLUS-21243_D46FD7EB.pnach`
   (git-ignored, it holds your address). It skips the DNAS check, turns off KMsg
   Blowfish (as mgo1-run does) and writes the address into the online config's web
   base, gateway and STUN host. No DNS setup needed: the game uses dotted IPv4 hosts
   as they are.
3. In PCSX2's `cheats` folder, keep a copy of the existing `SLUS-21243_D46FD7EB.pnach`
   (the revival cheats) and put the generated one in its place; enable cheats for the
   game and set the network adapter to Sockets.

`tools\play_local.cmd -Stop` and a plain `tools\play_local.cmd` return to 127.0.0.1 only.

## Accounts

mgops checks logins as `users.password == hex(16 bytes the client sends)`. The
web scripts store `md5(name + salt + passwd)` with the 16-byte salt the server
sends in command 0x3002 (`Globals.staticAuthSalt`), so an account made through
`reguser` (in game, or `curl "http://127.0.0.1/us/mgs3/reguser?name=..&passwd=..&pname=.."`)
logs in. Use throwaway test names and passwords here; the database is local.
