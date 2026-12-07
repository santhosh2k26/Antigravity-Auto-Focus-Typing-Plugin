# Changelog

All notable changes to **Antigravity Auto Focus & Sound** are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and [Semantic Versioning](https://semver.org/).

## [1.0.0] - 2026-12-07

### Added
- Cross-platform Flutter desktop utility for Windows 10/11 (x64) and macOS (Intel & Apple Silicon).
- Automatic Antigravity chat input focus on `Alt + Tab` / window switch, center-editor click, and closing the last editor tab.
- Windows UI Automation (`IUIAutomation`) + macOS `AXUIElement` inspection so chat focus never toggles off or misfires in Terminal/Editor.
- Cute, soft synthesized keystroke pop sound restricted to Antigravity Editor & Terminal (silent in Chat, Chrome, and other apps), with volume slider and toggle.
- System tray / menu bar minimize, launch-at-startup, `5 ms` minimum activation delay, and single-instance Win32 mutex.
- Self-contained Antigravity IDE / VS Code `.vsix` extension bundling the Windows release helper.
- Inno Setup 6 Windows x64 installer, GitHub Actions release workflow, SHA256 checksums, WinGet manifest generator, and in-app GitHub Release update checker.
