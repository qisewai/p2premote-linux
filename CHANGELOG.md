# Changelog

All notable changes to P2P Remote are documented in this file.

## 0.12.1

- P2P Remote now connects directly over LAN or Tailscale. Hosted accounts, public machine-number connections and public signaling have been removed. For access across networks, join both devices to Tailscale and allow them to reach each other.
- Find Tailscale and LAN devices in the Windows and Linux sidebar. Double-click a device to connect, then save its connection code for future sessions. The client distinguishes online Tailscale nodes from responding hosts and prefers LAN when both routes are available.
- Clipboard sync, file sharing and transfers, keyboard sync, shortcuts, overlays and port forwarding are built in. Manage them in Settings. The Windows and Linux clients no longer load Lua plugins.
- Folder copies now list subdirectories first and files in name order, regardless of the order returned by the filesystem.

## 0.11.1

- Fix a MiniRTC crash or hang when disconnecting during ICE negotiation. Stale signaling tasks no longer affect a replacement connection with the same peer ID.

## 0.11.0

- Set video bitrate manually on Windows, Linux and the web. Choose 8, 14 or 30 Mbps or customize from 2 to 30 Mbps. Existing manual choices are preserved. Automatic settings now default to 14 Mbps.

## 0.10.0

- Connect over Tailscale virtual adapters and use the Windows host's Tailscale HTTPS address on port 27890.
- Renew active account sessions and restore valid sessions after signaling service restarts. Retry saved desktop logins and recover web device lists after temporary outages.
- Require a signed-in web session for Windows and Linux installer downloads, including resumed downloads.
- Improve browser keyboard input and clipboard synchronization and use current connection codes for observers.

## 0.9.0

- Refresh the web login page, searchable device list, remote toolbar, control center and clipboard panels. Switch between light and dark themes and use the controls on smaller screens.
- Download Windows and Linux x64 installers directly from the public sign-in page when the server administrator enables client downloads.
- Keep the remote clipboard intact when the browser regains focus. Copy and paste within remote applications using menus or keyboard shortcuts.
- Simplify host settings and automatically renew temporary connection codes after 24 hours. Re-enter a changed connection code from the web or desktop client without recreating a saved device.
- Keep remote control available on the lock screen while the desktop client is running. Exiting the client ends incoming sessions and suspends remote access.

## 0.8.0

- Use encrypted TCP automatically for native file transfers over LAN connections on Windows and Linux. Internet sessions continue to use the UDP-preferred MiniRTC data channel.
- Combine text and file clipboard tools in the web viewer. Exchange files with the remote desktop through the clipboard.
- Transfer files directly over HTTPS in Windows LAN browser sessions with session-scoped access to the host's LAN Share folder.
- Play remote system audio in web sessions and allow authorized viewers to connect in view-only mode.
- Use the same automatic bitrate tiers for web and native viewers, and switch between direct and TURN connections during a session.

## 0.7.0

- Unify the host connection code across LAN native, LAN browser, and public machine-number access, with 24-hour rotating or fixed codes.
- Persist a stable 128-bit LAN device identity and display its nine-digit LAN number; save offline LAN favorites with optional system-keychain code storage and automatic address updates on rediscovery.
- Redesign the main Qt window into a clean Master-Detail layout: flatten both encrypted cloud devices ("我的设备") and offline LAN favorites ("局域网收藏") in the left sidebar, and unify the right detail stage for connecting, file transfer, port forwarding, editing, and removing devices.
- Remove duplicate panels and redundant status cards from the main window, and fix the remote desktop viewer on Windows so it uses pure custom frameless chrome without a native double title bar while preserving edge resize handles.
- Require public sign-in with an encrypted cross-platform address book and prefer direct ICE candidates before nominating relay in web sessions.

## 0.6.1

- Connect over the internet without signing in on Windows and Linux. Hosts receive a persistent nine-digit machine number and can use a 24-hour or fixed connection code.
- Verify connection codes on the host, then issue TURN credentials for the authorized session. Update both endpoints to use the public machine-number service.
- Pair LAN controllers using a confirmation code and remember trusted devices. Windows provides one host switch for both native and browser connections, and a trusted browser can reconnect or take over.
- Save paired device identities on Windows profiles with longer paths.
- Share text between the LAN browser and the remote desktop using the usual copy and paste shortcuts.
- Add bitrate presets and custom limits up to 30 Mbps, independent 30/60 fps settings, and color-mode negotiation.

## 0.5.1

- Add a Windows x64 installer with per-user installation, a Start menu shortcut, an optional desktop shortcut, and uninstall from Windows Settings.

## 0.5.0

- Automatically select X11 or Wayland DRM/KMS for the Linux host service. Supported Wayland sessions include remote keyboard and mouse, file transfer, bidirectional clipboard, and TCP forwarding.
- Open a separate Linux desktop for LAN or account connections. Choose Plasma Wayland or a supported Ubuntu GNOME, UKUI, or XFCE session.
- Send Linux desktop video at up to 60 fps, with optional VA-API or NVENC hardware encoding. Improve Linux viewer frame presentation and align desktop color conversion across platforms.
- Prioritize fresh desktop frames during motion and send a short burst of frames after the desktop settles. Windows prefers native NVENC, Quick Sync, or AMF encoding when available and falls back to OpenH264.
- Switch between the main window and remote desktop, and manage sessions with a redesigned tab strip and a borderless video area.

## 0.4.1

- Start desktop streams at the selected quality budget on direct and TURN connections. Sustained packet loss lowers bitrate and frame rate while keeping the selected resolution.
- Improve frame recovery on lossy networks and sharpen static text after scrolling. An idle desktop returns to roughly one video frame per second.
- Recover Windows host video when DXGI stalls after display idle. The service can use GDI until DXGI resumes.
- Capture remote mouse and keyboard input when the pointer enters the video on Windows and Linux. Leaving the video or pressing F12 releases input.
- Improve file transfer folder navigation and queue handling in the desktop viewer.

## 0.4.0

- Added file transfer and bidirectional text and file clipboard sharing to the Windows host service. Each remote connection uses an agent running as the signed-in console user.
- File transfers now continue while a Linux X11 host or Windows host service is locked. Text and file clipboard sharing and keyboard state synchronization pause until the desktop is unlocked.
- Improved cleanup for interrupted transfers and made the viewer show why a remote plugin is unavailable, including logout, a locked desktop, or a disabled plugin.

## 0.3.1

- Fixed Linux desktop updates that closed the app without reopening it. Release packages now include the required libraries in the GUI directory so existing clients can restart after updating.
- Linux portable updates now check that the new executable can start before replacing the current version. If the check fails, the current version stays available and the updater displays the error.

## 0.3.0

- Unified Linux X11 capture, input, audio, and clipboard around the active desktop session. Hosts without input injection can still share video in view-only mode.
- Added NV12, BGRA, and BGRx frame handling and a Linux host capability probe. Released held input when the desktop session changes.
- Shared reconnect, LAN authentication, drag recovery, and video quality negotiation between Windows and Linux. Improved cloud keepalive and first-frame feedback.
- Moved Qt rendering and host-service operations behind platform adapters. Added a UTF-8 C API with typed render targets and portable event polling while preserving the existing ABI.
- Fixed WinRT factory cleanup when LAN discovery stops and corrected archive checks for unsigned local Linux tarballs.

## 0.2.0

- Unified host service lifecycle on Windows and Linux (single system service with client-alive dormant mode and optional unattended mode).
- Linux host plugin parity: remote terminal (POSIX PTY), file transfer, shortcut macros, keyboard lock sync, and clipboard/file-clipboard relay.
- Built-in signed auto-update framework (GitHub Releases manifest polling, Ed25519 + SHA-256 verification, atomic file swap with rollback, and Windows/Linux system service co-update).
- Added signed BSDIFF40 incremental desktop updates with full-package fallback and tag-triggered GitHub release builds.
