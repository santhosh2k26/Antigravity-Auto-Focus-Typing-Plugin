import 'dart:async';
import 'dart:ffi';

import 'package:ffi/ffi.dart';
import 'package:flutter/services.dart';
import 'package:win32/win32.dart';

import '../models/app_settings.dart';
import '../models/monitor_status.dart';
import '../models/shortcut_config.dart';
import 'app_matcher.dart';
import 'platform_monitor_service.dart';

class _ForegroundWindowInfo {
  const _ForegroundWindowInfo({
    required this.hwnd,
    required this.processName,
    required this.windowTitle,
    required this.isAntigravity,
  });

  final int hwnd;
  final String processName;
  final String windowTitle;
  final bool isAntigravity;
}

/// Windows implementation using Dart FFI + Win32 APIs (`GetForegroundWindow`,
/// `QueryFullProcessImageName`, and `SendInput`).
class WindowsMonitorService implements PlatformMonitorService {
  static const _uiaChannel =
      MethodChannel('com.antigravity.autofocus/windows_uia');
  final _statusController = StreamController<MonitorStatus>.broadcast();
  MonitorStatus _status = MonitorStatus.initial(platformName: 'Windows');

  AppSettings _settings = AppSettings.defaults(isMacOS: false);
  Timer? _pollTimer;
  Timer? _pendingFocusTimer;
  bool _wasAntigravityActive = false;
  int _lastFocusedHwnd = 0;
  String _lastAntigravityTitle = '';
  bool _disposed = false;
  bool _channelHandlerRegistered = false;

  @override
  Stream<MonitorStatus> get statusStream => _statusController.stream;

  @override
  MonitorStatus get currentStatus => _status;

  void _ensureChannelHandler() {
    if (_channelHandlerRegistered) return;
    _channelHandlerRegistered = true;
    _uiaChannel.setMethodCallHandler((call) async {
      if (call.method == 'onCenterAreaClicked') {
        if (_disposed ||
            !_status.isMonitoring ||
            !_settings.autoFocusEnabled ||
            !_settings.focusOnCenterClick) {
          return;
        }
        final hwnd = (call.arguments as int?) ?? GetForegroundWindow();
        if (hwnd == 0) return;
        _pendingFocusTimer?.cancel();
        _pendingFocusTimer = Timer(
          const Duration(milliseconds: 20),
          () => _attemptFocus(expectedHwnd: hwnd, waitAttempts: 0),
        );
      }
    });
  }

  Future<void> _syncNativeFeatures({required bool monitoringActive}) async {
    try {
      await _uiaChannel.invokeMethod<void>('configureNativeFeatures', {
        'typingSoundEnabled': _settings.typingSoundEnabled,
        'typingSoundVolume': _settings.typingSoundVolume,
        'focusOnCenterClick':
            monitoringActive &&
            _settings.autoFocusEnabled &&
            _settings.focusOnCenterClick,
      });
    } catch (_) {}
  }

  @override
  Future<void> startMonitoring(AppSettings settings) async {
    _ensureChannelHandler();
    _settings = settings;
    _pollTimer?.cancel();
    _pendingFocusTimer?.cancel();

    await _syncNativeFeatures(monitoringActive: true);

    // Seed initial state without triggering a focus event on startup.
    final initial = _readForegroundWindow();
    _wasAntigravityActive = initial?.isAntigravity ?? false;
    _lastFocusedHwnd = initial?.hwnd ?? 0;
    _lastAntigravityTitle =
        (initial?.isAntigravity ?? false) ? initial!.windowTitle : '';

    _emitStatus(
      _status.copyWith(
        isMonitoring: true,
        isAntigravityActive: _wasAntigravityActive,
        activeAppName: initial?.processName ?? 'Unknown',
        activeProcessName: initial?.processName ?? '',
        activeWindowTitle: initial?.windowTitle ?? '',
        hasAccessibilityPermission: true,
        clearError: true,
      ),
    );

    _pollTimer = Timer.periodic(
      Duration(milliseconds: _settings.pollIntervalMs),
      (_) => _onPollTick(),
    );
  }

  @override
  Future<void> stopMonitoring() async {
    _pollTimer?.cancel();
    _pollTimer = null;
    _pendingFocusTimer?.cancel();
    _pendingFocusTimer = null;
    _wasAntigravityActive = false;

    await _syncNativeFeatures(monitoringActive: false);

    _emitStatus(
      _status.copyWith(
        isMonitoring: false,
        isAntigravityActive: false,
        activeAppName: 'Stopped',
      ),
    );
  }

  @override
  Future<void> updateSettings(AppSettings settings) async {
    final pollChanged = _settings.pollIntervalMs != settings.pollIntervalMs;
    _settings = settings;

    if (!_settings.autoFocusEnabled) {
      _pendingFocusTimer?.cancel();
      _pendingFocusTimer = null;
    }

    await _syncNativeFeatures(monitoringActive: _status.isMonitoring);

    if (_status.isMonitoring && pollChanged) {
      await startMonitoring(_settings);
    }
  }

  @override
  Future<void> playTestTypingSound() async {
    try {
      await _uiaChannel.invokeMethod<void>('playTestTypingSound');
    } catch (_) {}
  }

  @override
  Future<bool> checkAccessibilityPermission() async => true;

  @override
  Future<void> requestAccessibilityPermission() async {}

  @override
  Future<void> openAccessibilitySettings() async {}

  @override
  Future<bool> triggerFocusIfActive(ShortcutConfig shortcut) async {
    final info = _readForegroundWindow();
    if (info == null || !info.isAntigravity) {
      return false;
    }
    return _sendShortcutSafely(shortcut, expectedHwnd: info.hwnd);
  }

  void _onPollTick() {
    if (_disposed || !_status.isMonitoring) return;

    final info = _readForegroundWindow();
    if (info == null) return;

    final transitionedToAntigravity =
        info.isAntigravity && !_wasAntigravityActive;

    // Also handle switching between two different Antigravity windows.
    final switchedAntigravityWindow = info.isAntigravity &&
        _wasAntigravityActive &&
        info.hwnd != 0 &&
        info.hwnd != _lastFocusedHwnd;

    // Detect when the user closes the last open file tab in the 2nd page
    // (window title drops from "<file> - <workspace> - Antigravity IDE" to
    // "<workspace> - Antigravity IDE") so focus moves straight to chat.
    final closedEditorFile = info.isAntigravity &&
        _wasAntigravityActive &&
        info.hwnd == _lastFocusedHwnd &&
        _didCloseLastEditorTab(_lastAntigravityTitle, info.windowTitle);

    _wasAntigravityActive = info.isAntigravity;
    if (info.hwnd != 0) {
      _lastFocusedHwnd = info.hwnd;
    }
    if (info.isAntigravity) {
      _lastAntigravityTitle = info.windowTitle;
    } else {
      _lastAntigravityTitle = '';
    }

    _emitStatus(
      _status.copyWith(
        isAntigravityActive: info.isAntigravity,
        activeAppName: _friendlyAppName(info.processName),
        activeProcessName: info.processName,
        activeWindowTitle: info.windowTitle,
        clearError: true,
      ),
    );

    if (!info.isAntigravity) {
      _pendingFocusTimer?.cancel();
      _pendingFocusTimer = null;
      return;
    }

    if ((transitionedToAntigravity ||
            switchedAntigravityWindow ||
            closedEditorFile) &&
        _settings.autoFocusEnabled) {
      _scheduleFocusAfterDelay(expectedHwnd: info.hwnd);
    }
  }

  void _scheduleFocusAfterDelay({required int expectedHwnd}) {
    _pendingFocusTimer?.cancel();
    _pendingFocusTimer = Timer(
      Duration(milliseconds: _settings.activationDelayMs),
      () => _attemptFocus(expectedHwnd: expectedHwnd, waitAttempts: 0),
    );
  }

  Future<void> _attemptFocus({
    required int expectedHwnd,
    required int waitAttempts,
  }) async {
    if (_disposed || !_status.isMonitoring || !_settings.autoFocusEnabled) {
      return;
    }

    // Re-verify foreground window before sending any keystrokes.
    final current = _readForegroundWindow();
    if (current == null ||
        !current.isAntigravity ||
        current.hwnd != expectedHwnd) {
      return;
    }

    // If the user is still holding Alt (from Alt+Tab) or Win key, wait briefly
    // so we never send Alt+Ctrl+L instead of Ctrl+L.
    if (_isAltOrWinPressed() && waitAttempts < 16) {
      _pendingFocusTimer = Timer(
        const Duration(milliseconds: 25),
        () => _attemptFocus(
          expectedHwnd: expectedHwnd,
          waitAttempts: waitAttempts + 1,
        ),
      );
      return;
    }

    // 1. Inspect / focus via Windows UI Automation first.
    var alreadyFocused = false;
    var focusedViaUia = false;

    try {
      final res = await _uiaChannel.invokeMapMethod<String, dynamic>(
        'inspectAndFocusChat',
        {'hwnd': expectedHwnd},
      );
      if (res != null) {
        alreadyFocused = res['alreadyFocused'] == true;
        focusedViaUia = res['focusedViaUia'] == true;
      }
    } catch (_) {}

    if (_disposed || !_status.isMonitoring || !_settings.autoFocusEnabled) {
      return;
    }
    if (GetForegroundWindow() != expectedHwnd) {
      return;
    }

    // Never toggle chat OFF if it is already focused.
    if (alreadyFocused) {
      return;
    }

    if (focusedViaUia) {
      _emitStatus(
        _status.copyWith(
          lastFocusTriggeredAt: DateTime.now(),
          triggerCount: _status.triggerCount + 1,
          clearError: true,
        ),
      );
      return;
    }

    // 2. Fallback: Always move focus to the sidebar (Ctrl+0) before sending
    // Ctrl+L so that:
    // - Terminal focus doesn't swallow Ctrl+L
    // - Editor focus doesn't trigger addFileToChat / insertSnippet
    // - Existing chat focus isn't toggled OFF by toggleChatFocus
    _sendShortcutSafely(
      const ShortcutConfig(key: '0', ctrl: true),
      expectedHwnd: expectedHwnd,
    );
    await Future<void>.delayed(const Duration(milliseconds: 60));
    if (_disposed ||
        !_status.isMonitoring ||
        !_settings.autoFocusEnabled ||
        GetForegroundWindow() != expectedHwnd) {
      return;
    }

    final sent = _sendShortcutSafely(
      _settings.shortcut,
      expectedHwnd: expectedHwnd,
    );

    if (sent) {
      _emitStatus(
        _status.copyWith(
          lastFocusTriggeredAt: DateTime.now(),
          triggerCount: _status.triggerCount + 1,
          clearError: true,
        ),
      );
    }
  }

  bool _isAltOrWinPressed() {
    const vkLWin = 0x5B;
    const vkRWin = 0x5C;
    return (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
        (GetAsyncKeyState(vkLWin) & 0x8000) != 0 ||
        (GetAsyncKeyState(vkRWin) & 0x8000) != 0;
  }

  bool _sendShortcutSafely(
    ShortcutConfig shortcut, {
    required int expectedHwnd,
  }) {
    if (!shortcut.isSafe) {
      _emitStatus(_status.copyWith(lastError: 'Blocked unsafe shortcut.'));
      return false;
    }

    final primaryVk = shortcut.windowsVirtualKey;
    if (primaryVk == null) {
      _emitStatus(
        _status.copyWith(lastError: 'Unsupported key: ${shortcut.key}'),
      );
      return false;
    }

    // Final safety check immediately before SendInput.
    if (GetForegroundWindow() != expectedHwnd) {
      return false;
    }

    final modifiers = <int>[];
    if (shortcut.ctrl) modifiers.add(VK_CONTROL);
    if (shortcut.alt) modifiers.add(VK_MENU);
    if (shortcut.shift) modifiers.add(VK_SHIFT);
    if (shortcut.meta) modifiers.add(0x5B); // VK_LWIN

    final totalEvents = (modifiers.length * 2) + 2;
    final inputs = calloc<INPUT>(totalEvents);

    try {
      var idx = 0;

      // Press modifiers
      for (final mod in modifiers) {
        inputs[idx].type = INPUT_KEYBOARD;
        inputs[idx].ki.wVk = mod;
        idx++;
      }

      // Press primary key
      inputs[idx].type = INPUT_KEYBOARD;
      inputs[idx].ki.wVk = primaryVk;
      idx++;

      // Release primary key
      inputs[idx].type = INPUT_KEYBOARD;
      inputs[idx].ki.wVk = primaryVk;
      inputs[idx].ki.dwFlags = KEYEVENTF_KEYUP;
      idx++;

      // Release modifiers in reverse order
      for (final mod in modifiers.reversed) {
        inputs[idx].type = INPUT_KEYBOARD;
        inputs[idx].ki.wVk = mod;
        inputs[idx].ki.dwFlags = KEYEVENTF_KEYUP;
        idx++;
      }

      final sentCount = SendInput(totalEvents, inputs, sizeOf<INPUT>());
      if (sentCount != totalEvents) {
        _emitStatus(
          _status.copyWith(
            lastError: 'SendInput sent $sentCount/$totalEvents events.',
          ),
        );
        return false;
      }
      return true;
    } catch (e) {
      _emitStatus(_status.copyWith(lastError: 'Win32 SendInput error: $e'));
      return false;
    } finally {
      calloc.free(inputs);
    }
  }

  _ForegroundWindowInfo? _readForegroundWindow() {
    final hwnd = GetForegroundWindow();
    if (hwnd == 0) return null;

    final pidPtr = calloc<Uint32>();
    final titleBuffer = wsalloc(512);
    final pathBuffer = wsalloc(1024);
    final sizePtr = calloc<Uint32>();

    try {
      GetWindowThreadProcessId(hwnd, pidPtr);
      final pid = pidPtr.value;

      final titleLen = GetWindowText(hwnd, titleBuffer, 512);
      final windowTitle = titleLen > 0 ? titleBuffer.toDartString() : '';

      var processName = '';
      if (pid != 0) {
        final hProcess =
            OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hProcess != 0) {
          try {
            sizePtr.value = 1024;
            final ok =
                QueryFullProcessImageName(hProcess, 0, pathBuffer, sizePtr);
            if (ok != 0) {
              final fullPath = pathBuffer.toDartString();
              final lastSlash = fullPath.lastIndexOf('\\');
              processName = lastSlash >= 0
                  ? fullPath.substring(lastSlash + 1)
                  : fullPath;
            }
          } finally {
            CloseHandle(hProcess);
          }
        }
      }

      final isAntigravity = AntigravityAppMatcher.isWindowsAntigravity(
        processName: processName,
        windowTitle: windowTitle,
      );

      return _ForegroundWindowInfo(
        hwnd: hwnd,
        processName: processName,
        windowTitle: windowTitle,
        isAntigravity: isAntigravity,
      );
    } catch (_) {
      return null;
    } finally {
      calloc.free(pidPtr);
      free(titleBuffer);
      free(pathBuffer);
      calloc.free(sizePtr);
    }
  }

  bool _didCloseLastEditorTab(String previousTitle, String currentTitle) {
    if (previousTitle.isEmpty ||
        currentTitle.isEmpty ||
        previousTitle == currentTitle) {
      return false;
    }
    final prevParts = previousTitle.split(' - ');
    final currParts = currentTitle.split(' - ');
    // "<file> - <workspace> - Antigravity IDE" (3+ parts) ->
    // "<workspace> - Antigravity IDE" (2 parts)
    return prevParts.length >= 3 && currParts.length <= 2;
  }

  String _friendlyAppName(String processName) {
    if (processName.isEmpty) return 'Unknown';
    if (processName.toLowerCase().endsWith('.exe')) {
      return processName.substring(0, processName.length - 4);
    }
    return processName;
  }

  void _emitStatus(MonitorStatus next) {
    _status = next;
    if (!_disposed && !_statusController.isClosed) {
      _statusController.add(_status);
    }
  }

  @override
  void dispose() {
    _disposed = true;
    _pollTimer?.cancel();
    _pendingFocusTimer?.cancel();
    _syncNativeFeatures(monitoringActive: false);
    _statusController.close();
  }
}
