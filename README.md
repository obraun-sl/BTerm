# BTerm — a terminal over Bluetooth

It's like GTKTerm, but the "cable" is a Bluetooth link instead of a serial port.

Power on an aarch64 Linux device and you get a shell on it from your laptop —
no IP address, no DHCP lease, no Ethernet cable, no keyboard and screen. Useful
exactly when SSH is not an option yet: first boot, a device whose network
config was broken, a unit in a rack with no free port.

Two programs:

| | runs on | what it does |
|---|---|---|
| **BTermAgent** | the device (aarch64 Linux, e.g. a Jetson) | publishes a Bluetooth service, accepts pairing, proves its identity, authenticates the user, hands out a login shell and receives uploaded files |
| **BTermUI** | your PC (x86-64 Linux) | finds devices that have the agent, pairs, checks the device's identity, signs in, is a real terminal emulator and can push a file across |

Both are Qt 5 applications; the Bluetooth work is QtBluetooth over BlueZ. Every
session is encrypted end to end, and the client remembers each device's key the
way SSH remembers host keys (see [Security](#security)).

The agent needs BlueZ 5, systemd, PAM and OpenSSL. The prebuilt installer
targets Ubuntu 22.04 arm64 (JetPack 6 on a Jetson, for instance); on another
distribution, build the agent on the device with `scripts/deploy_agent.sh`.

---

## Quick start

### 1. Install the agent on the device

The agent ships as a self-extracting installer for arm64. Copy it over and run
it:

```bash
scp bterm-agent-2.0.0-arm64.run <user>@<device>:/tmp/
ssh -t <user>@<device> 'sudo /tmp/bterm-agent-2.0.0-arm64.run'
```

It installs the Qt, BlueZ and OpenSSL runtime it needs, drops the agent in,
creates the device's host key, starts the service and prints two things: the
name the device answers to over Bluetooth, and the **host key fingerprint**.
Keep that fingerprint at hand: BTermUI shows it on the first connection, and
you check that the two match. `sudo BTermAgent --fingerprint` prints it again
at any time.

The service survives reboots, and the installer cleans up an older hand-made
install. `--uninstall` removes the agent but keeps the host key in
`/var/lib/bterm`, so a reinstall keeps the same identity; `--purge` removes the
key too.

The same file upgrades an existing install and keeps an edited unit file or PAM
stack, writing the new one next to it as `.new`; `--fresh` overwrites them
instead.

To build that installer yourself, see [Packaging](#packaging).

During development, to push the current sources straight onto a device over
SSH without going through a package:

```bash
./scripts/deploy_agent.sh --host <address> --user <user> --deps
./scripts/deploy_agent.sh --host <address> --user <user> --ask-password --deps
```

The first form uses your SSH key, and sudo on the device prompts on your
terminal if it needs to. `--ask-password` (or `BTERM_SSH_PASSWORD` in the
environment) asks for the password once and uses it for both SSH and sudo; it
never appears on a command line, here or on the device. The device's SSH host
key is recorded on first contact and checked afterwards. `--no-host-check`
turns that off, and is only for a network you trust.

`--deps` installs the build dependencies on the device and can be dropped on
later runs. Both routes install the same layout, so you can switch between
them:

| | |
|---|---|
| `/usr/sbin/BTermAgent` | the daemon |
| `/etc/systemd/system/bterm-agent.service` | the unit, which doubles as the configuration file |
| `/etc/pam.d/bterm` | the PAM stack |
| `/var/lib/bterm/host_key` | the device's private host key (root only, 0600) |

Agent options go on the unit's `ExecStart` line. Both installers keep the `/etc`
files if you edited them, so a device with custom options keeps them across
upgrades and gets the new version as a `.new` file beside it.

Check it:

```bash
systemctl status bterm-agent
journalctl -u bterm-agent -f
```

### 2. Run the UI on your PC

Either grab the AppImage — one file, no dependencies, Ubuntu 20.04 and newer:

```bash
chmod +x BTermUI-2.0.0-x86_64.AppImage
./BTermUI-2.0.0-x86_64.AppImage
```

or build it from source:

```bash
sudo apt install build-essential cmake qtbase5-dev qtconnectivity5-dev libssl-dev
cmake -S . -B build -DBTERM_BUILD_AGENT=OFF && cmake --build build -j$(nproc)
./build/ui/BTermUI
```

To build the AppImage yourself, see [Packaging](#packaging).

### 3. Use it

1. The **Boxes** panel scans on startup (press **Scan** to rescan). Devices
   running the agent are listed in bold as *BTerm ready*.
2. Select one and press **Connect**. Pairing normally happens by itself. If
   your desktop asks you to confirm a pairing code, BTerm shows it; confirm only
   if you are pairing with your device right now.
3. **First connection only:** the sign-in dialog shows the device's host key
   fingerprint. Compare it with what the installer printed, or with
   `sudo BTermAgent --fingerprint` on the device, then tick *The fingerprints
   match*. Sign in stays disabled until you do. BTerm then remembers the key
   and checks it silently on every later connection.
4. Enter a user name and password of an account **on the device**. The user
   list is pre-filled once you are paired, unless the agent runs with
   `--hide-users`.
5. You get a shell: colours, `htop`, `vim`, `less`, resizing, copy/paste.

If a device later presents a different key, BTerm refuses to connect and shows
both fingerprints. Nothing, password included, is sent to it. See [Troubleshooting](#troubleshooting).

Handy keys:

| | |
|---|---|
| `Ctrl+Shift+N` / `Ctrl+Shift+D` | connect / disconnect |
| `Ctrl+Shift+C` / `Ctrl+Shift+V` | copy / paste (middle-click pastes the primary selection) |
| `Ctrl+Shift+S` | send a file |
| `Ctrl+Shift++` / `Ctrl+Shift+-` | font size (`Ctrl`+mouse wheel too) |
| `Shift+PgUp` / `Shift+PgDn` | scrollback |
| `F5` | scan (when no session is open) |
| `Ctrl+Shift+Q` | quit |

During a session every other key belongs to the remote program: `Ctrl+D` is
EOF, `Ctrl+Q` is XON, `F5` and `Esc` reach `mc` and `htop`, and `Alt+letter`
reaches readline. That is why BTerm's own shortcuts all use `Ctrl+Shift`.

### 4. Send a file to the device

**Session > Send file...** (`Ctrl+Shift+S`), or drop a file anywhere on the
window. Pick where it should land and press **Send**:

* a directory (`~/`, `/tmp`) keeps the file's name;
* a full path (`~/cfg/app.ini`) renames it;
* anything relative, and `~`, is resolved against the home directory of the
  account you signed in with.

The window is modeless and the shell keeps working while the file crawls across
— useful, because the link does about 100-150 kB/s, so a 10 MB file takes over
a minute. Progress is what the device has actually written, not what Qt has
buffered, and **Cancel** takes effect immediately and leaves nothing behind.

This replaces the usual `base64 | tee` dance over the terminal, which pays a
third more bytes for the encoding, goes through the pty's line discipline and
gives no progress and no integrity check. There is no download direction yet
(see [Roadmap](#roadmap)); for now, `base64` a small file onto the screen and
copy it out.

---

## What it is and is not

It **is** a real interactive terminal: a pty on the device, a login shell, PAM
authentication, `$TERM=xterm-256color`, window size propagated on resize,
alternate screen, mouse reporting, UTF-8 including double-width glyphs. It also
carries files one way, PC to device, on the same link - enough to drop a
firmware blob, a netplan file or a license onto a device that has no network
yet.

It is **not** a replacement for SSH. RFCOMM gives roughly 100 kB/s at best and
the range is a few metres. It is a rescue and commissioning tool: configure the
network, read a log, restart a service, copy the file that unblocks the device,
then go back to SSH. It is not a way to move gigabytes: at 130 kB/s, that is
hours. There is no download direction either.

---

## How it works

**Discovery.** The agent publishes an RFCOMM service with a private UUID
(`7b3a2c40-9f1e-4d5a-8c3b-6e2f1a0d9b47`). The UI runs a Bluetooth inquiry, then
an SDP query per device and only marks the ones exposing that UUID as
compatible. A device therefore only appears as usable when the agent is
actually *running*, not merely installed.

**Visibility.** The agent keeps the adapter powered, pairable and discoverable
with the BlueZ timeouts disabled, and re-applies that every 15 s — a suspend
cycle or a desktop session will not quietly hide the device. It also renames
the adapter to `<hostname>-<last 4 hex of the address>`, because freshly flashed
devices of one kind all share the same hostname (often `ubuntu`).

**Pairing.** The agent registers its own `org.bluez.Agent1` with
`NoInputNoOutput` capability, so pairing is "just works" with no code to
compare. It authorises connections to the BTerm service only, and refuses PIN
and passkey requests. The UI pairs with `AuthorizedPaired`, so BlueZ keeps the
link key and never asks again. Just Works pairing does not authenticate the
device, which is why the session carries its own encryption and key check
(next paragraph).

**Session security.** The agent has a long-term X25519 host key, created on
first start in `/var/lib/bterm/host_key`. Its greeting carries the public key.
The client checks it against the key remembered for that Bluetooth address, or
on first contact shows its fingerprint, then runs a
`Noise_NK_25519_ChaChaPoly_SHA256` handshake with the greeting bound in. Only a
device holding the matching private key can complete it. From then on every
frame — sign-in, terminal bytes, resizes, uploads — is sealed with
ChaCha20-Poly1305 under per-direction keys and counter nonces, so tampering,
replaying, reordering or injecting a cleartext frame closes the session. The
password is only ever sent inside that channel, and only to a key the user has
accepted.

**Authentication.** The password is checked by PAM through `/etc/pam.d/bterm`,
which includes the system's own `common-auth` and `common-account` stacks, so
account expiry, `nologin` and sssd behave exactly as they do for SSH. On success
the agent allocates a pty, hands its slave to the user (group `tty`, mode 0620,
like sshd), forks, drops to the target user with `setgroups`/`setgid`/`setuid`
and execs their login shell.

The session stack is deliberately **not** `common-session`. BTermAgent is a
single daemon serving every session, where sshd forks per connection, and PAM
session modules act on the *calling* process: `pam_systemd` would move the agent
itself into the user's logind scope (it stops being part of
`bterm-agent.service`, its logs change unit and `systemctl stop` no longer
reaches it through the cgroup), and `pam_limits` would apply the user's rlimits
to the daemon. The trade-off is that a BTerm login is not a logind session: it
does not appear in `loginctl` or `who`, and `XDG_RUNTIME_DIR` is only passed on
when the user already has one from a console or SSH login. `/etc/pam.d/bterm`
documents how to opt back in.

**Transport.** One RFCOMM stream carrying length-prefixed frames
(`[type][u32 length][payload]`). Three frames go in the clear — the agent's
greeting and the two handshake messages. After those, everything travels inside
encrypted frames: a JSON sign-in exchange, then raw terminal bytes both ways,
plus resize and keepalive frames. The agent stops draining the pty when more
than 256 kB is queued on the socket, so a `cat` of a large file cannot exhaust
memory on a slow link.

**File transfer.** The upload frames ride the same encrypted stream as the
shell, interleaved in 4 kB chunks so the terminal stays responsive. The sender
keeps at most 128 kB unacknowledged, so cancelling is immediate and a stalled
device cannot make the UI buffer the whole file. The agent hashes what it
receives and compares it with the SHA-256 the client must send at the end,
before the file is put in place. A single byte beyond the announced size aborts
the transfer.

The agent runs as root, so it never opens the destination itself: it forks a
child, drops to the signed-in user with `setgroups`/`setgid`/`setuid` and lets
*that* process do the open, the writing and the rename. Every permission
question — can this user write here, does this directory exist, is the disk
full — is then answered by the kernel, with the user's own rights, exactly as
if they had run `cp`. The file is written to a new, uniquely named
`<name>.bterm-part.XXXXXX` temporary next to its destination. It is renamed
only once the announced byte count has arrived and the checksum matches, so an
interrupted transfer never leaves a half file under the real name. With
*Replace* cleared, the final rename also refuses a file that appeared at the
destination in the meantime. Only the executable bit is carried over;
everything else lands as 0644 or 0755.

**Dead peers.** RFCOMM says nothing when a client is killed, runs out of battery
or walks out of range - the link simply goes quiet, and the session, the shell
and the Bluetooth link behind it stay up and block later connections. Both ends
therefore probe: the client pings every 20 s and gives up after 70 s of silence,
the agent every 30 s and drops the session after 120 s. A laptop that dies
mid-session frees the device within two minutes, with no intervention. A
connection that never signs in is dropped after 90 s.

---

## Security

* **Encrypted and authenticated sessions.** Everything after the handshake is
  encrypted end to end (Noise NK, X25519, ChaCha20-Poly1305), independently of
  Bluetooth's own link encryption, which Just Works pairing leaves open to
  anyone in the middle.
* **The device proves who it is.** The client remembers each device's host key
  on first contact, after you compare the fingerprint, and refuses to connect
  if the key changes later. A password is never sent to an unknown or changed
  key. Fingerprints look like `SHA256:` followed by 43 base64 characters, and
  `sudo BTermAgent --fingerprint` prints the device's.
* **The password never crosses an unpaired link either.** The agent refuses to
  authenticate a peer that BlueZ does not report as paired. `--allow-unpaired`
  disables that check and exists only for lab debugging.
* **Root login is refused** by default (`--allow-root` to permit it), as are
  system accounts below uid 1000 (`--min-uid`) and accounts with no login
  shell. `--allow-user` can only narrow that policy, never widen it.
* **Password guessing is throttled.** A connection gets three attempts, then the
  agent hangs up. Every third failure from one Bluetooth address locks that
  address out for 30 s, then 60 s, 120 s and so on up to 15 minutes. Because
  addresses can be forged, there is also a global cap: after 10 failures from
  anyone within 10 minutes, every sign-in waits until the oldest failures age
  out. The cost is that someone in radio range can lock you out for a few
  minutes by failing on purpose.
* **Uniform refusals.** A wrong password, an unknown user and an account the
  policy refuses all get the same "Authentication failed", after a comparable
  delay (PAM's own for a password, 2 s for a policy refusal), so accounts cannot
  be probed from outside. Only the agent's log says why.
* Usernames are only offered to an already paired peer, inside the encrypted
  channel. `--hide-users` stops offering them at all.
* Every sign-in, refusal and session is logged to the journal, and PAM logs its
  own session open/close lines.
* **Uploaded files are written by the user, not by root.** A signed-in user can
  put a file exactly where their own account could, and nowhere else.
  `--no-upload` turns the feature off entirely, and an agent started with it
  does not advertise it, so the client greys the menu entry out.
* **Text from the device is treated as text.** Bluetooth names, messages and
  paths are displayed as plain text, never as markup, and control characters
  are stripped before BTerm writes a notice into the terminal.
* Pairing is deliberately open: anyone in radio range can pair. Pairing alone
  gives nothing — a valid account and password are still required — but if that
  is not acceptable, stop the service when you are done, or restrict it with
  `--allow-user`.

Agent options:

| option | |
|---|---|
| `--name NAME` | Bluetooth name to advertise |
| `--allow-user USER` | only these accounts may sign in (repeatable; narrows the policy) |
| `--allow-root` | permit root sign-in and uploads as root |
| `--min-uid N` | lowest uid allowed to sign in (default 1000) |
| `--max-sessions N` | concurrent sessions (default 4) |
| `--hide-users` | never offer the account list |
| `--no-upload` | disable file uploads |
| `--host-key PATH` | host key file (default `/var/lib/bterm/host_key`) |
| `--fingerprint` | print the host key fingerprint and exit (as root, creates the key if missing) |
| `--pam-service NAME` | PAM stack to use (default `bterm`) |
| `--adapter ADDRESS` | Bluetooth adapter to use when the device has several |
| `--allow-discovery` | do not clear a leftover inquiry on the adapter |
| `--allow-unpaired` | lab debugging only: sign in over an unpaired link |
| `--allow-nonroot` | start without root, to test the Bluetooth side only |
| `--log auto\|stdout\|syslog` | where log lines go (default: syslog unless stdout is a terminal) |
| `--verbose` | more detail in the log |

To change them, edit `ExecStart` in `/etc/systemd/system/bterm-agent.service`,
then `sudo systemctl daemon-reload && sudo systemctl restart bterm-agent`.

**Compatibility.** Protocol 2 (BTerm 2.0) is not compatible with 1.x. A 2.0
client tells you to update a 1.x agent, and a 1.x client cannot sign in to a
2.0 agent. Upgrade both sides.

---

## Troubleshooting

**"The identity of the device has changed".** The device presented a different
host key than the one BTerm remembered for its Bluetooth address, so nothing was
sent and the connection was closed. This is expected after the agent was
reinstalled with `--purge`, or its key file was deleted, or the device was
reflashed. Otherwise, another device may be impersonating it. Run
`sudo BTermAgent --fingerprint` on the device (over a cable, or SSH you trust).
Only if it prints the new fingerprint shown in the warning, press *Forget old
identity*, or use **Session > Forget box identity...**, then connect again
and accept the new key.

**"... predates encrypted sessions. Update the agent".** The device runs a 1.x
agent. Install the 2.0 package on it.

**The device does not show up in the scan.** A BR/EDR inquiry takes about 20 s
and a distant device is easily missed on the first pass — press **Scan** again.
Check the signal: below roughly −85 dBm the link becomes unreliable and
connections start failing. On the device, `hciconfig hci0` must show
`UP RUNNING PSCAN ISCAN`.

**The scan takes a long time.** Each device found gets an SDP query. By default
only computer-class devices are queried, so headsets and phones are skipped;
*Session ▸ Check every device type* removes that filter when a device reports
an unusual class of device.

**"Cannot connect to remote profile".** If it happens on *every* attempt, read
"The device is discoverable but nothing can connect to it" below first - a
leftover inquiry on the device is the most common cause by far. Otherwise it is
an SDP query that came back empty, because of a weak link or because the
previous session has only just hung up. The UI retries three times by itself,
resolving the service again from scratch on the last retry, which clears it in
most cases.

If *every* attempt fails while the agent is clearly running, look for a leftover
Bluetooth link on either side - `hcitool con` - left behind by a client that was
killed rather than closed:

```bash
bluetoothctl disconnect <device address>       # on the PC
sudo hcitool dc <pc address>                   # on the device
```

The agent's watchdog does this by itself after two minutes; the commands above
are the impatient version.

**Pairing fails.** BlueZ can only pair with a device it currently knows about.
The UI runs its own inquiry first and pairs the moment the device appears, but
if it gives up, scan again and retry. `bluetoothctl remove <address>` on the PC
clears a half-finished pairing.

**Sign-in refused although the password is right.** Check
`journalctl -u bterm-agent`: it distinguishes a PAM failure from a policy
refusal (root, system account, no login shell, not in `--allow-user`) and from
the throttle. `/etc/pam.d/bterm` must exist. After several failures, wait for
the delay the client reports before trying again.

**Nothing works after a `bluetoothd` restart.** The agent watches the bus and
re-publishes itself; if it did not, `systemctl restart bterm-agent`.

**The device is discoverable but nothing can connect to it.** By far the most
likely cause, and the one that cost the most time to find: something has left
the adapter running an **inquiry**. A controller that is busy scanning answers
incoming page requests badly or not at all, so peers get `Host is down`
(`EHOSTDOWN`) on a raw RFCOMM connect and "Cannot connect to remote profile"
from Qt - while `hciconfig hci0` still cheerfully reports
`UP RUNNING PSCAN ISCAN` and BlueZ reports the adapter powered and
discoverable. The usual culprit is the desktop Bluetooth panel left open on the
device's own screen.

```bash
bluetoothctl show | grep Discovering    # "Discovering: yes" is the smoking gun
```

The agent clears this by itself: at startup, and again whenever an inquiry has
been running for more than a minute. A discovery session belongs to the D-Bus
client that started it, so `StopDiscovery()` only drops the agent's own - the
only way to clear someone else's is to cycle the adapter's power, which is what
the agent does, logging it plainly. `--allow-discovery` turns that off.

**Do not diagnose with `hcitool scan`.** It talks raw HCI while modern BlueZ
owns the adapter through the mgmt interface, so it prints "Scanning ..." and
finds nothing on a perfectly healthy radio - and it needs root, failing
silently without it. Use `bluetoothctl --timeout 20 scan on` instead.

**Really dead radio.** If `bluetoothctl` scanning from the device itself also
finds nothing in a room full of devices, then suspect the controller. Note that
some Realtek combo modules use the out-of-tree `rtk_btusb` driver rather than
the mainline `btusb`, so a `btusb` unbind/bind script finds no binding and
silently does nothing.

```bash
d=/sys/bus/usb/drivers/rtk_btusb          # or .../btusb on other modules
b=$(ls $d | grep -E '^[0-9]' | head -1)
sudo sh -c "echo -n $b > $d/unbind; sleep 3; echo -n $b > $d/bind"
```

**Every device shows as *Unreachable*, yet Connect works.** The scan needs Qt's
SDP helper, `sdpscanner`, which ships in a package of its own
(`libqt5bluetooth5-bin`) and is an executable, not a library — so it is easy to
leave out of a bundle. Connecting still works because that path uses the
records BlueZ cached at pairing time, which is why the two disagree. Running
from source, `sudo apt install libqt5bluetooth5-bin`; the AppImage built by
`package_ui.sh` bundles the helper. To see it happen, start the app with
`QT_LOGGING_RULES="qt.bluetooth*=true"` and look for `Unable to find sdpscanner`.

**Send file is greyed out.** Either you are not signed in yet, or the agent was
started with `--no-upload` and does not advertise the feature.

**A transfer is refused.** The message comes from the device and is the plain
kernel reason, because the file is opened by a process running as *your*
account, not as root: `Permission denied` means that user cannot write there,
`No such file or directory` means an intermediate directory is missing (nothing
is created for you), `already exists` means the destination is there and you
cleared the replace box. Nothing is written in any of these cases.

**A transfer was interrupted.** Nothing is left under the destination name: the
file is staged as `<name>.bterm-part.XXXXXX` and renamed only once complete and
checksummed. Such a file surviving next to the destination means the writer was
killed outright (the device lost power, or the service was stopped hard
mid-transfer); it is safe to delete.

**Where BTermUI keeps its settings.** `~/.config/BTerm/BTerm.conf`: window
layout, font size, remembered user names and the remembered host keys
(`[hostKeys]`). Settings from 1.x are not carried over, and 1.x had no host
keys, so every device asks for a fingerprint check once.

---

## Repository layout

```
common/      wire protocol and the encrypted channel, shared by both sides
agent/       BTermAgent: BlueZ control, pairing agent, PAM, pty, sessions,
             sign-in throttle, FileReceiver (writes uploads as the signed-in
             user)
  packaging/ PAM stack and systemd unit, shared by the installer and install.sh
ui/          BTermUI: scanner, connection, login and send-file dialogs,
             FileTransfer (paces an upload), main window
  resources/ the application icon, compiled in and used by the AppImage
  terminal/  the terminal emulator (buffer, VT parser, widget)
deploy/      Dockerfile for the arm64 cross-build of the agent
tests/       unit tests, terminal self-test, headless session driver, render probe
scripts/     deploy_agent.sh
package_agent.sh  builds bterm-agent-<version>-arm64.run
package_ui.sh     builds BTermUI-<version>-x86_64.AppImage
```

## Packaging

Two halves, two scripts, both producing their artefact in this directory:

| | builds | output |
|---|---|---|
| `./package_agent.sh` | the agent, for the device | `bterm-agent-<version>-arm64.run` |
| `./package_ui.sh` | the UI, for a desktop | `BTermUI-<version>-x86_64.AppImage` |

Both compile inside a container, so neither needs Qt, a cross-toolchain or the
target distribution on the machine you run them from — only Docker, usable
without `sudo` ([post-install
steps](https://docs.docker.com/engine/install/linux-postinstall/)).

Both read the version from `project(BTerm VERSION ...)` in
[CMakeLists.txt](CMakeLists.txt), so that single line names the installer, the
AppImage, `BTermAgent --version` and the greeting the agent sends.

### The agent installer

```bash
sudo apt install docker.io
```

A `.run` rather than a `.deb`, because the agent pulls in a good part of the Qt
runtime — `libqt5core5a`, `libqt5bluetooth5`, `libqt5dbus5`, `libqt5network5`,
plus `libpam0g`, `bluez` and OpenSSL (`libssl3`, or `libssl1.1` for a binary
built on 20.04; the script reads which one from the binary). A `.deb` can only
*declare* those and leave `dpkg` to refuse when they are absent. The installer
instead checks what is actually missing, calls apt only for that, and says
plainly what to do when it cannot reach a mirror. A device that already has the
runtime installs offline.

Docker must be usable without `sudo`, and aarch64 emulation must be registered
with binfmt. If it is not, `package_agent.sh` installs `qemu-user-static` and
registers it for you — that step asks for `sudo`, and is skipped entirely when
`/proc/sys/fs/binfmt_misc/qemu-aarch64` already exists.

Two routes:

```bash
./package_agent.sh                              # cross-build in Docker, then package
./package_agent.sh --binary path/to/BTermAgent  # package a binary built elsewhere
```

**Docker (default)** builds the agent inside `ubuntu:22.04` for arm64, using
[deploy/Dockerfile](deploy/Dockerfile). Plain Ubuntu: the agent needs no GPU
stack, only Qt5, BlueZ, PAM and OpenSSL, and 22.04 matches the userspace of
JetPack 6 and of other 22.04-based devices — same glibc, same Qt 5.15. The
image is ~200 MB. Compiling under qemu emulation takes a few minutes the first
time; afterwards the layer cache makes it nearly instant.

**`--binary`** skips Docker and packages an aarch64 binary you already have —
a CI artifact, or one compiled on a real device. Useful when Docker is
unavailable or disk space is tight. The script warns if the binary is not
aarch64.

```bash
# compile on the device without installing anything, then package the result here
./scripts/deploy_agent.sh --host <address> --user <user> --build-only
scp <user>@<address>:BTerm/build/agent/BTermAgent /tmp/
./package_agent.sh --binary /tmp/BTermAgent
```

What the script does: it stages the binary, the unit and the PAM stack — the
last two copied from [agent/packaging/](agent/packaging/), the same files
`install.sh` uses, so the two installation routes can never drift apart — and
appends them as a `tar.gz` after a shell header that does the install.

What the installer does on the device, in order: refuses a machine that is not
aarch64, installs the missing runtime packages, stops any running agent and
removes an older hand-made install, writes the three files, starts
`bluetooth`, runs `BTermAgent --version`, creates the host key, enables and
starts `bterm-agent`, checks the unit is active, and prints the fingerprint. The
version check is the point of the whole exercise: a missing library fails the
installation with the offending `ldd` line, rather than leaving a service that
will quietly not come back after the next reboot.

### The UI AppImage

```bash
./package_ui.sh
```

The build runs in `ubuntu:20.04` — the oldest release BTerm still needs to run
on — because an AppImage only works on a glibc at least as new as the one it
was built against. The bundle asks for at most `GLIBC_2.30`, so it runs on
20.04, 22.04, 24.04 and later; building on the host instead would quietly
produce a file that only works on machines as new as yours.

That older Qt is also a useful check in itself: the 20.04 image has Qt 5.12,
and compiling against it is what catches an accidental dependency on a 5.13+
API (`QBluetoothDeviceInfo::NetworkDevice`, for one) that a desktop with
Qt 5.15 would never notice.

`linuxdeployqt` pulls Qt, its platform plugins and QtBluetooth into the AppDir,
and the script makes sure `libcrypto.so.1.1` is in it too: newer hosts only
have OpenSSL 3. Three things are then deliberately taken back out, all for the
same reason — they are the host's job, and a bundled older copy is what breaks
these images on recent distributions:

* `libstdc++` and `libgcc_s`, because the host's `libGL` and xcb drivers are
  built against the host's newer ones;
* `libdbus`, because BlueZ is reached over the system bus and that bus belongs
  to the host.

The generated `AppRun` then points `LD_LIBRARY_PATH` and `QT_PLUGIN_PATH` at
the bundle. It has to be created by hand: `linuxdeployqt` leaves `AppRun` as a
symlink to the binary, and writing through that symlink would overwrite the
binary itself.

The AppImage needs no Bluetooth library on the host — QtBluetooth is bundled
and BlueZ is a daemon, reached over D-Bus — so the only requirement on the
machine running it is a working `bluetoothd`, which every desktop already has.

### Releasing a new version

Bump `project(BTerm VERSION x.y.z ...)` in the top-level `CMakeLists.txt`, then
run whichever script you need. Nothing else carries a version number.

### Checking the result

```bash
# what is in the payload, without running anything
sed -n '/^__PAYLOAD_BELOW__$/,$p' bterm-agent-2.0.0-arm64.run | tail -n +2 | tar tzvf -
```

For the AppImage, the thing worth checking is the glibc floor, because that is
what decides where it will run — `2.31` is Ubuntu 20.04:

```bash
./BTermUI-2.0.0-x86_64.AppImage --version

# starts the real GUI with no display: the bundled Qt, the platform plugin and
# the main window all have to work for this to sit there instead of exiting
QT_QPA_PLATFORM=offscreen timeout 20 ./BTermUI-2.0.0-x86_64.AppImage; echo $?   # 124 = still running when killed, which is the pass

./BTermUI-2.0.0-x86_64.AppImage --appimage-extract >/dev/null
find squashfs-root -name '*.so*' -o -name BTermUI -type f | xargs objdump -T 2>/dev/null \
    | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1     # the real floor: the bundle's, not the binary's
ls squashfs-root/usr/lib | grep -i -E 'bluetooth|crypto'   # QtBluetooth and libcrypto must be in there
rm -rf squashfs-root
```

In CI `package_agent.sh` is non-interactive: when `CI` is set (GitLab CI and
GitHub Actions both set it) it never calls `sudo`, and any failed step fails the
script, so a broken build cannot leave a green job with no installer.

## Tests

```bash
cmake -S . -B build -DBTERM_BUILD_AGENT=OFF -DBTERM_BUILD_TESTS=ON
cmake --build build -j$(nproc)

./build/tests/bterm_unittest          # encrypted channel, host keys, throttle; no hardware
./build/tests/bterm_selftest          # terminal emulator, no hardware needed
QT_QPA_PLATFORM=offscreen ./build/tests/bterm_render out.png   # widget rendering
```

`bterm_unittest` checks the handshake and transport byte for byte against
known-answer vectors produced by an independent implementation. It also checks
that impostor keys, tampering, truncation, replay and reordering are all
rejected.

`bterm_headless` drives a real session over Bluetooth with the same connection
code the UI uses and prints the rendered screen — the quickest way to tell a
transport problem from a rendering one. The password comes from
`BTERM_PASSWORD` or is asked on the terminal. A device seen for the first time
is refused, with its fingerprint printed, until you run again with
`--trust-new`:

```bash
./build/tests/bterm_headless <address> <user> --trust-new \
    --cols 90 --rows 20 --cmd "uname -a" --cmd "less /etc/os-release" --keys "q"
```

It also drives a real upload, which is how the transfer code is tested without
clicking through the GUI — `--cancel-after` exercises the abort path, the one
that must leave no partial file behind:

```bash
./build/tests/bterm_headless <address> <user> \
    --send-file ./payload.bin --dest '~/' \
    --cmd 'sha256sum ~/payload.bin; ls -a ~ | grep -c bterm-part'

./build/tests/bterm_headless <address> <user> \
    --send-file ./big.bin --cancel-after 6000 --cmd 'ls -l ~/big.bin'
```

## Roadmap

* Android client (QtBluetooth covers Android; the handshake is standard Noise).
* Several sessions in tabs.
* Downloads (device -> PC); only the upload direction exists today.
