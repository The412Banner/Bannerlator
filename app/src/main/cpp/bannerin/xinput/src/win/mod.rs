//! BANNERIN-XInput: an XInput DLL that reads the pad straight from the BANNERIN slot files.
//!
//! WHY
//!   Wine's own xinput reads HID reports that winebus queues per handle (32 by default, up to 512)
//!   and drops the oldest: a game that polls slower than the pad reports plays back stale stick
//!   positions. XInput is a "current state" API, so this DLL answers XInputGetState from the live
//!   slot file the app publishes (one 4 KiB file per pad slot, see ../include/bannerin.h and
//!   ../core/src/layout.rs): no queue, no report rate, nothing to fall behind.
//!
//! STATE
//!   On first use the DLL parses FAKE_EVDEV_MEMFD_PATHS ("<slot>=<unix path>;...", Wine imports it
//!   from the unix environment), turns each unix path into a DOS path (kernel32's
//!   wine_get_dos_file_name, then "\\?\unix\...", then "Z:\..."), opens it read-only with full
//!   sharing and maps a read-only view. Wine maps read-only file views MAP_SHARED, so every app
//!   publish is visible in the view at once (the CI test measures it). XInput user N = slot N.
//!   A read follows core/src/proto.rs exactly (src/reader.rs). A slot is connected while its file is
//!   valid, not retired, and the app marks the slot connected. A retired, replaced or missing file
//!   is re-opened lazily, at most once a second per slot; meanwhile the slot reports
//!   ERROR_DEVICE_NOT_CONNECTED. Nothing here blocks (except XInputWaitForGuideButton, which is
//!   asked to) or allocates per call; a bad argument is refused, never dereferenced.
//!
//! RUMBLE
//!   XInputSetState sends a 12-byte UDP datagram to the app's WinHandler on 127.0.0.1:7947
//!   (BANNERIN_XINPUT_RUMBLE_PORT overrides): code 14, "BXR1", slot, low-frequency motor, high-
//!   frequency motor (u16 LE each, the raw 0..65535 XInput values), duration ms. WinHandler hands it
//!   to the same per-slot vibration path the evdev force-feedback rumble uses. Only changes are
//!   sent (a stop at once, other changes at most every 8 ms; the next XInput call flushes a held
//!   one), plus a refresh every 1.5 s while a motor runs, because the app's vibration is a one-shot
//!   of 3 s: if the game dies mid-rumble, the motor stops by itself. ws2_32.dll is a normal import;
//!   WSAStartup and the socket happen on the first rumble only.
//!
//! MODES (live, from the slot files' control block; format minor 5, see src/reader.rs)
//!   The app writes xinput_mode / xinput_flags into the control block of every slot file; this DLL
//!   reads slot 0's. DIRECT (unset or 1): the above. FORWARD (2, only with FORWARD_AVAILABLE): every
//!   call goes to Wine's own xinput, a renamed copy of its builtin xinput1_4.dll the app installs as
//!   system32\bannerin_wine_xinput.dll (loaded on the first forward request, never in DllMain;
//!   GetAudioDeviceIds / DSound GUIDs stay local, 101-103 are built on its GetStateEx). XI_HIDDEN (any
//!   mode): every user is not connected and rumble is dropped. Every call checks ctl_gen (one acquire
//!   load); a change is applied under an exclusive lock: the motors stop on the old path, the copy is
//!   told the game's XInputEnable (entering forward) or XInputEnable(FALSE) (leaving it), per-slot state
//!   resets, dwPacketNumber stays monotonic, one log line, and a 21-byte status datagram (code 16,
//!   "BXS1") tells the app the change is applied. GetCapabilitiesEx reports the slot's identity from
//!   its control block when the app marked it valid. Without a usable block: exactly as before.
//!
//! DIAGNOSTICS: see log.rs.
//!
//! BUILDS
//!   x86_64 and i386 for x86_64 Wine (system32 / syswow64). In an arm64ec Wine, system32 holds an
//!   ARM64X image: the same source compiled for ARM64 and for ARM64EC and linked into one file, so
//!   Wine's own native ARM64 programs (control.exe/joy.cpl, ...) load its ARM64 half and x64 games
//!   its ARM64EC half; an ARM64EC-only image fails to load in an ARM64 process (c000007b).
//!
//! ENVIRONMENT
//!   BANNERIN_XINPUT_LOG=0         no diagnostics (default: one line per load, attach and loss)
//!   BANNERIN_XINPUT_LOGVIA        auto (default) | wine | stderr | ods: where diagnostics go
//!   BANNERIN_XINPUT_PATHMODE      auto (default) | wine | unix | z: which DOS path form to use
//!   BANNERIN_XINPUT_RUMBLE_PORT   UDP port of the rumble listener (default 7947)
//!
//! This is a line-by-line port of the former src/xinput.c (same behaviour, same log text).

#[macro_use]
pub mod ffi;
#[macro_use]
pub mod log;
pub mod rt;
pub mod xinput;
