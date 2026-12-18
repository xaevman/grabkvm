# grabkvm

Share mouse, keyboard, and clipboard between a Linux host and a macOS client, over the
network. A simple tool authored by Claude.

Small C, built for COSMIC. It reads input directly from the kernel, so it doesn't depend on
your desktop supporting input-sharing permission prompts. See [How it works](#how-it-works).

## Supported platforms

| OS | Server (shares its keyboard and mouse) | Client (receives them) |
|---|---|---|
| Linux | ✅ | ❌ |
| macOS | ❌ | ✅ |
| Windows | ❌ | ❌ |

## Switching

| Action | What happens |
|---|---|
| `Ctrl+Alt+→` on Linux | Input goes to the Mac (once you release the keys) |
| `Ctrl+Alt+←` | Input returns to Linux; works even if the Mac is gone |

Switching is hotkey-only; the Mac cursor just stops at its screen edges.

If the server stops or crashes, Linux gets the keyboard and mouse back immediately, so you
can't be locked out.

## Install (runs at login)

Both machines install the package from this flake into their Nix profile, then
register it as a per-user service with the built-in `install` subcommand. Arguments
after `install` are passed to the service. `status` shows whether it is running and the
end of its log (`status -f` follows the log), `restart` restarts it, and `uninstall`
removes it. To update:
`nix profile upgrade grabkvm --refresh` (Nix otherwise reuses a fetch for up to an
hour), then `grabkvm-server restart` / `grabkvm-client restart`.

### Linux (server)

```sh
sudo usermod -aG input $USER          # one-time: read /dev/input; then reboot
nix profile add github:xaevman/grabkvm
grabkvm-server -l                     # check which devices it will capture
grabkvm-server -g                     # create the shared key (first time only)
grabkvm-server install -x Launchkey   # systemd user service, starts with the desktop
journalctl --user -u grabkvm-server -f
```

`-x NAME` leaves out devices whose name contains NAME. The example leaves out a Novation
Launchkey, a MIDI keyboard that would otherwise be taken over along with the real keyboard.
Check the `-l` list and use `-x` for anything you want to keep on Linux, or drop it.
The shared key is saved in `~/.config/grabkvm/psk`.

The `input` group lets any of your processes read every keystroke. That is what this
tool needs, but be aware of it. The service gets its groups from the systemd user manager,
which can survive a logout, so reboot after joining the group. Until then the service logs
"no usable input devices".

Clipboard sync needs a desktop that lets background programs watch the clipboard (the
Wayland "data-control" protocol). Current COSMIC does; on older versions set
`COSMIC_DATA_CONTROL_ENABLED=1` in the session environment. Without it, keyboard and mouse
still work, and the server tries the clipboard again every 5 seconds.

### macOS (client)

```sh
mkdir -p ~/.config/grabkvm && chmod 700 ~/.config/grabkvm
scp linuxbox:.config/grabkvm/psk ~/.config/grabkvm/psk && chmod 600 ~/.config/grabkvm/psk
nix profile add github:xaevman/grabkvm   # older Nix: nix profile install ...
grabkvm-client install linuxbox.local    # LaunchAgent, starts at login
tail -f ~/Library/Logs/grabkvm-client.log
```

As a LaunchAgent the client needs **Accessibility** permission for the binary itself, not
your terminal: System Settings > Privacy & Security > Accessibility, add the path the
install step prints. A Nix upgrade replaces the binary, so remove and re-add it then.

Client options: `-m 1.5` mouse speed multiplier, `-w 60` scroll pixels per notch, `-s`
swap Ctrl/Cmd, `-S` don't send password-manager entries (see [Security](#security)), `-v` verbose.

Mouse speed matches Linux automatically when COSMIC's mouse acceleration is set to flat:
moving across the whole width of either screen takes the same hand movement. `-m` makes it
faster or slower on top of that. With acceleration on, or on another desktop, there is no
single speed to match, so `-m` alone sets it.

## Security

What the key protects: only a machine holding the pre-shared key can complete the
handshake, and everything after it is encrypted and authenticated. A connection without the
key is turned away without disturbing the connected Mac, and someone watching the network
sees neither keystrokes nor clipboard text.

What it doesn't change: **the Mac fully trusts the Linux machine.** The client has
Accessibility permission and types whatever the server sends, so anyone with the key file,
or control of the Linux account the server runs as, can operate the Mac as you. Guard the
key like an SSH key, and don't put it on machines you trust less than the Mac.

Clipboard: by default every text copy syncs both ways, including passwords copied from a
password manager. To keep those on the machine where you copied them, pass `-S` to that
side (`grabkvm-server install -S ...`, `grabkvm-client install -S ...`). It skips entries
the password manager marked as secret: `x-kde-passwordManagerHint` on Linux (KeePassXC
and others), `org.nspasteboard.ConcealedType` on macOS (1Password and others).
Copies from managers that don't mark them still sync.

Network: the server listens on every interface unless you pass `-b ADDR`. Strangers
can't connect without the key, but on networks you don't control, binding to your LAN
address or firewalling port 24842 keeps them from reaching it at all.

## How it works

- **Linux server**: reads the keyboard and mouse straight from the kernel (`/dev/input`,
  evdev). When the Mac takes over, it claims those devices for itself (`EVIOCGRAB`), so the
  Linux desktop stops seeing them until you switch back. The clipboard goes through
  `wl-paste` / `wl-copy`.
- **macOS client**: replays the events as if they came from a local keyboard and mouse
  (`CGEventPost`), and keeps the Mac clipboard (`NSPasteboard`) in sync.
- **Network**: one TCP connection, encrypted and authenticated with the shared key (a fresh
  X25519 key exchange each time, then XChaCha20-Poly1305, from the Monocypher library).
  Nothing received is acted on until it has been verified. See [Security](#security).

## Development

Dependencies come from the Nix flake via direnv; nothing is installed globally.

```sh
cd grabkvm      # direnv loads the dev shell
make            # Linux: server + dump; macOS: client + dump
./build/grabkvm-server -x Launchkey -v
./build/grabkvm-client -v linuxbox.local
```

Run from `build/`, the macOS client needs Accessibility permission for your terminal.

Checks (all tools come from the dev shell):

| Command | What it checks |
|---|---|
| `make analyze` | Static analysis: cppcheck, the clang analyzer (scan-build), and `gcc -fanalyzer` on Linux. Fails on any finding |
| `make check-alloc` | Our object files reference no allocator (`malloc`, `free`, `strdup`, ...) |
| `make asan` | Rebuild with AddressSanitizer + UBSan for runtime checks |
| `valgrind ./build/grabkvm-server ...` | Linux: heap use and leaks. Total allocations should stay the same however long it runs |

Memory: connections use fixed buffers of about 3 MB each, mostly for the 1 MB clipboard
limit. The client has one; the server has two, the second for a new connection that is
still proving it holds the key. The program itself never calls `malloc`. The input path
allocates nothing on Linux. On macOS each injected event is a CoreGraphics object
and the clipboard goes through AppKit, so those allocations happen inside the OS.

Repository settings (visibility, features) are managed with Terraform in `infra/`:
`cd infra` (loads Terraform and gh; `direnv allow` once), then `terraform plan` / `apply`.
State is local and gitignored; `infra/main.tf` says how to recover if it's lost.

## Testing without the Mac

`grabkvm-dump HOST` builds on Linux too. It connects like the client and prints every event.
Type `clip some text` to send clipboard text.

## Known limits

- Text clipboard only (up to 1 MB).
- Media keys (volume, brightness) aren't forwarded. Most keyboards send them as a separate
  device that grabkvm leaves alone, so they keep controlling Linux.
- Caps Lock toggles the Mac's flag but not its LED.
- macOS Secure Input (password fields, some terminals) and the login window block
  injected keystrokes.
- The Mac has no way to grab input itself; it only receives.
- The flake only sees files tracked by git: `git add` new files before building.

## License

MIT. See [LICENSE](LICENSE).
