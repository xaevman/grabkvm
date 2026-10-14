# grabkvm

Share this Linux machine's keyboard and mouse with a Mac, and sync the clipboard both
ways. Small C, no portals, works on COSMIC (or any Wayland compositor).

- **Server** (Linux): reads keyboard/mouse straight from `/dev/input` (evdev). While the
  Mac has control, `EVIOCGRAB` hides the devices from the compositor. Clipboard via
  `wl-paste --watch` / `wl-copy`.
- **Client** (macOS): replays events with `CGEventPost`, syncs `NSPasteboard`.
- **Transport**: TCP, ephemeral X25519 + pre-shared key, XChaCha20-Poly1305
  (Monocypher). Every frame is authenticated before it is parsed.

## Switching

| Action | What happens |
|---|---|
| `Ctrl+Alt+→` on Linux | Input goes to the Mac (once you release the keys) |
| `Ctrl+Alt+←` | Input returns to Linux; works even if the Mac is gone |

Switching is hotkey-only; the Mac cursor just stops at its screen edges.

If the server dies, the kernel drops the grab, so you can never be locked out.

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
nix profile add git+ssh://git@github.com/xaevman/grabkvm
grabkvm-server -l                     # check which devices it will capture
grabkvm-server -g                     # create ~/.config/grabkvm/psk (first time only)
grabkvm-server install -x Launchkey   # systemd user service, starts with the desktop
journalctl --user -u grabkvm-server -f
```

The `input` group lets any of your processes read every keystroke. That is what this
tool needs, but be aware of it. The service gets its groups from the systemd user manager,
which can survive a logout, so reboot after joining the group. Until then the service logs
"no usable input devices".

Clipboard sync needs the compositor's data-control protocol. It works on current COSMIC
as-is; on older versions set `COSMIC_DATA_CONTROL_ENABLED=1` in the session environment.
Without it the server keeps running and retries the clipboard watcher every 5 seconds.

### macOS (client)

```sh
mkdir -p ~/.config/grabkvm && chmod 700 ~/.config/grabkvm
scp linuxbox:.config/grabkvm/psk ~/.config/grabkvm/psk && chmod 600 ~/.config/grabkvm/psk
nix profile add git+ssh://git@github.com/xaevman/grabkvm   # older Nix: nix profile install ...
grabkvm-client install linuxbox.local    # LaunchAgent, starts at login
tail -f ~/Library/Logs/grabkvm-client.log
```

As a LaunchAgent the client needs **Accessibility** permission for the binary itself, not
your terminal: System Settings > Privacy & Security > Accessibility, add the path the
install step prints. A Nix upgrade replaces the binary, so remove and re-add it then.

Client options: `-m 1.5` mouse speed multiplier, `-w 60` scroll pixels per notch, `-s`
swap Ctrl/Cmd, `-v` verbose.

Mouse speed follows the server automatically. With COSMIC's pointer acceleration set to
flat, the server sends the fraction of its widest screen that one mouse count moves the cursor,
and the client moves the same fraction of the Mac display the cursor is on, so crossing
either screen takes the same hand movement. `-m` scales on top of that. With acceleration
on, or without COSMIC, `-m` alone sets the speed in points per count.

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

Memory: each side keeps exactly one connection with fixed buffers (about 3 MB, mostly for
the 1 MB clipboard limit), and the program itself never calls `malloc`. The input path
allocates nothing on Linux. On macOS each injected event is a CoreGraphics object
and the clipboard goes through AppKit, so those allocations happen inside the OS.

## Testing without the Mac

`grabkvm-dump HOST` builds on Linux too. It connects like the client and prints every event.
Type `clip some text` to send clipboard text.

## Known limits

- Text clipboard only (up to 1 MB).
- Media keys (volume, brightness) aren't forwarded. Keychron's consumer-control
  interface isn't grabbed, so those keys keep working on Linux.
- Caps Lock toggles the Mac's flag but not its LED.
- macOS Secure Input (password fields, some terminals) and the login window block
  injected keystrokes.
- The Mac has no way to grab input itself; it only receives.
- The flake only sees files tracked by git: `git add` new files before building.
