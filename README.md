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
| Move the Mac cursor off its **left** edge | Input returns to Linux (`-e right`/`none` to change) |
| `Ctrl+Alt+←` | Input returns to Linux; works even if the Mac is gone |

If the server dies, the kernel drops the grab, so you can never be locked out.

## Setup

Dependencies come from the Nix flake via direnv; nothing is installed globally.

### Linux (server)

```sh
sudo usermod -aG input $USER    # one-time: read /dev/input; log out and back in
cd grabkvm                      # direnv loads the dev shell
make
./build/grabkvm-server -l       # check which devices it will capture
./build/grabkvm-server -g       # create ~/.config/grabkvm/psk
./build/grabkvm-server -x Launchkey  # run; -x skips devices by name
```

The `input` group lets any of your processes read every keystroke. That is what this
tool needs, but be aware of it.

Clipboard sync needs the compositor's data-control protocol. It works on current COSMIC
as-is; on older versions set `COSMIC_DATA_CONTROL_ENABLED=1` in the session environment.
The server logs a message and carries on without clipboard sync if it is unavailable.

### macOS (client)

Needs Nix + direnv on the Mac too:

```sh
mkdir -p ~/.config/grabkvm && chmod 700 ~/.config/grabkvm
scp linuxbox:.config/grabkvm/psk ~/.config/grabkvm/psk && chmod 600 ~/.config/grabkvm/psk
git clone git@github.com:xaevman/grabkvm.git && cd grabkvm && make
./build/grabkvm-client linuxbox.local
```

The first run asks for **Accessibility** permission (System Settings > Privacy &
Security > Accessibility). Grant it to the terminal you run it from, then restart the
client. Rebuilding can make macOS ask again.

Client options: `-m 1.5` mouse speed, `-w 60` scroll pixels per notch, `-s` swap
Ctrl/Cmd, `-e left|right|none` return edge, `-v` verbose.

## Testing without the Mac

`grabkvm-dump HOST` builds on Linux too. It connects like the client and prints every event.
Type `leave` to hand input back or `clip some text` to send clipboard text.

`make asan` builds with AddressSanitizer + UBSan.

## Known limits

- Text clipboard only (up to 1 MB).
- Media keys (volume, brightness) aren't forwarded. Keychron's consumer-control
  interface isn't grabbed, so those keys keep working on Linux.
- Caps Lock toggles the Mac's flag but not its LED.
- macOS Secure Input (password fields, some terminals) and the login window block
  injected keystrokes.
- The Mac has no way to grab input itself; it only receives.
- With flakes, if you `git init` here, `git add` new files or the flake won't see them.
