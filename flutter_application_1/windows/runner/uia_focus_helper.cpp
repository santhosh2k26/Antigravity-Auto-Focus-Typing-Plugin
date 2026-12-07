#include "uia_focus_helper.h"

#include <UIAutomation.h>
#include <Windows.h>
#include <flutter/encodable_value.h>
#include <flutter/method_channel.h>
#include <flutter/standard_method_codec.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cwctype>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Low-latency synthesized mechanical keystroke sound engine (winmm PlaySound)
// ---------------------------------------------------------------------------

std::mutex g_audio_mutex;
std::condition_variable g_audio_cv;
std::vector<uint8_t> g_wav_buffer;
bool g_audio_pending = false;
bool g_audio_shutdown = false;
std::thread g_audio_thread;
std::atomic<bool> g_typing_sound_enabled{false};
double g_typing_volume = 0.7;

std::vector<uint8_t> BuildKeystrokeWav(double volume) {
  const uint32_t sample_rate = 44100;
  const uint32_t num_samples = static_cast<uint32_t>(sample_rate * 0.020);  // 20 ms
  const uint32_t data_bytes = num_samples * 2;
  const uint32_t riff_size = 36 + data_bytes;

  std::vector<uint8_t> wav(44 + data_bytes);
  auto write_u32 = [&](size_t offset, uint32_t v) {
    wav[offset] = static_cast<uint8_t>(v & 0xFF);
    wav[offset + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    wav[offset + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    wav[offset + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
  };
  auto write_u16 = [&](size_t offset, uint16_t v) {
    wav[offset] = static_cast<uint8_t>(v & 0xFF);
    wav[offset + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
  };

  // RIFF header
  wav[0] = 'R'; wav[1] = 'I'; wav[2] = 'F'; wav[3] = 'F';
  write_u32(4, riff_size);
  wav[8] = 'W'; wav[9] = 'A'; wav[10] = 'V'; wav[11] = 'E';
  wav[12] = 'f'; wav[13] = 'm'; wav[14] = 't'; wav[15] = ' ';
  write_u32(16, 16);
  write_u16(20, 1);            // PCM
  write_u16(22, 1);            // Mono
  write_u32(24, sample_rate);
  write_u32(28, sample_rate * 2);
  write_u16(32, 2);
  write_u16(34, 16);
  wav[36] = 'd'; wav[37] = 'a'; wav[38] = 't'; wav[39] = 'a';
  write_u32(40, data_bytes);

  const double vol = std::clamp(volume, 0.0, 1.0);
  const double two_pi = 6.283185307179586;
  double phase = 0.0;

  for (uint32_t i = 0; i < num_samples; ++i) {
    const double t = static_cast<double>(i) / sample_rate;
    const double progress = static_cast<double>(i) / num_samples;

    // Smooth soft-attack, gentle exponential decay (cute pop, zero harshness)
    const double attack = (progress < 0.08)
        ? 0.5 * (1.0 - std::cos(3.14159265 * progress / 0.08))
        : 1.0;
    const double decay = std::exp(-t * 210.0);
    const double env = attack * decay;

    // Gentle downward pitch glide (620 Hz -> 320 Hz) for a soft bubble-pop feel
    const double freq = 320.0 + 300.0 * std::exp(-t * 180.0);
    phase += two_pi * freq / sample_rate;

    const double pop = std::sin(phase);
    const double warmth = 0.35 * std::sin(phase * 0.5);

    double sample = (pop + warmth) * env * vol * 0.42;
    sample = std::clamp(sample, -1.0, 1.0);

    const int16_t pcm = static_cast<int16_t>(sample * 32767.0);
    write_u16(44 + i * 2, static_cast<uint16_t>(pcm));
  }

  return wav;
}

void EnsureAudioThreadStarted() {
  if (g_audio_thread.joinable()) return;
  {
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    if (g_wav_buffer.empty()) {
      g_wav_buffer = BuildKeystrokeWav(g_typing_volume);
    }
  }
  g_audio_thread = std::thread([]() {
    while (true) {
      std::vector<uint8_t> local_wav;
      {
        std::unique_lock<std::mutex> lock(g_audio_mutex);
        g_audio_cv.wait(lock, []() {
          return g_audio_pending || g_audio_shutdown;
        });
        if (g_audio_shutdown) break;
        g_audio_pending = false;
        local_wav = g_wav_buffer;
      }
      if (!local_wav.empty()) {
        PlaySoundW(reinterpret_cast<LPCWSTR>(local_wav.data()), nullptr,
                   SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
      }
    }
  });
  g_audio_thread.detach();
}

void TriggerTypingSoundAsync() {
  EnsureAudioThreadStarted();
  {
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    g_audio_pending = true;
  }
  g_audio_cv.notify_one();
}

void UpdateTypingSoundConfig(bool enabled, double volume) {
  g_typing_sound_enabled.store(enabled);
  {
    std::lock_guard<std::mutex> lock(g_audio_mutex);
    g_typing_volume = std::clamp(volume, 0.0, 1.0);
    g_wav_buffer = BuildKeystrokeWav(g_typing_volume);
  }
  if (enabled) {
    EnsureAudioThreadStarted();
  }
}

// ---------------------------------------------------------------------------
// Low-level keyboard & mouse hooks (non-blocking, CallNextHookEx immediately)
// ---------------------------------------------------------------------------

HHOOK g_keyboard_hook = nullptr;
HHOOK g_mouse_hook = nullptr;
std::atomic<bool> g_center_click_enabled{false};
POINT g_mouse_down_pt{0, 0};
bool g_mouse_down_valid = false;
flutter::MethodChannel<flutter::EncodableValue>* g_channel_ptr = nullptr;

bool IsPureModifierVk(DWORD vk) {
  switch (vk) {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
    case VK_CAPITAL:
      return true;
    default:
      return false;
  }
}

bool IsAntigravityWindow(HWND hwnd);
void EnsureFocusTrackerStarted();

HWND g_cached_fg_hwnd = nullptr;
bool g_cached_fg_is_antigravity = false;
std::atomic<bool> g_editor_sound_allowed{false};
std::thread g_focus_tracker_thread;
std::atomic<bool> g_focus_tracker_started{false};

bool IsForegroundAntigravityCached() {
  HWND fg = GetForegroundWindow();
  if (fg != g_cached_fg_hwnd) {
    g_cached_fg_hwnd = fg;
    g_cached_fg_is_antigravity = IsAntigravityWindow(fg);
    if (!g_cached_fg_is_antigravity) {
      g_editor_sound_allowed.store(false);
    }
  }
  return g_cached_fg_is_antigravity;
}

LRESULT CALLBACK KeyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
  if (nCode == HC_ACTION && g_typing_sound_enabled.load() &&
      (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
    const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
    if (kb && (kb->flags & LLKHF_INJECTED) == 0 && !IsPureModifierVk(kb->vkCode)) {
      if (IsForegroundAntigravityCached() && g_editor_sound_allowed.load()) {
        TriggerTypingSoundAsync();
      }
    }
  }
  return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

bool IsAntigravityWindow(HWND hwnd) {
  if (!hwnd) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0) return false;

  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!proc) return false;

  wchar_t path[1024];
  DWORD size = 1024;
  bool match = false;
  if (QueryFullProcessImageNameW(proc, 0, path, &size)) {
    std::wstring full(path, size);
    const size_t slash = full.find_last_of(L'\\');
    std::wstring name = (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
    std::transform(name.begin(), name.end(), name.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    if (name == L"antigravity ide.exe" || name == L"antigravity.exe" ||
        name == L"antigravity-ide.exe") {
      match = true;
    }
  }
  CloseHandle(proc);
  return match;
}

LRESULT CALLBACK MouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
  if (nCode == HC_ACTION && g_center_click_enabled.load()) {
    const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
    if (ms && (ms->flags & LLMHF_INJECTED) == 0) {
      if (wParam == WM_LBUTTONDOWN) {
        g_mouse_down_pt = ms->pt;
        g_mouse_down_valid = true;
      } else if (wParam == WM_LBUTTONUP && g_mouse_down_valid) {
        g_mouse_down_valid = false;
        const long dx = std::abs(ms->pt.x - g_mouse_down_pt.x);
        const long dy = std::abs(ms->pt.y - g_mouse_down_pt.y);
        // Only treat as a click (not a drag/selection/resize)
        if (dx <= 6 && dy <= 6) {
          HWND fg = GetForegroundWindow();
          if (IsAntigravityWindow(fg)) {
            RECT r{0, 0, 0, 0};
            if (GetWindowRect(fg, &r)) {
              const long w = r.right - r.left;
              const long h = r.bottom - r.top;
              if (w > 400 && h > 300) {
                const long x = ms->pt.x - r.left;
                const long y = ms->pt.y - r.top;
                // Center editor pane: exclude Explorer (left 22%), Chat (right 38%),
                // title/tab bar (top 74px), and bottom terminal/status (bottom 28%).
                if (x >= static_cast<long>(w * 0.22) &&
                    x <= static_cast<long>(w * 0.62) &&
                    y >= 74 &&
                    y <= static_cast<long>(h * 0.72)) {
                  if (g_channel_ptr) {
                    g_channel_ptr->InvokeMethod(
                        "onCenterAreaClicked",
                        std::make_unique<flutter::EncodableValue>(
                            static_cast<int64_t>(reinterpret_cast<uintptr_t>(fg))));
                  }
                }
              }
            }
          }
        }
      }
    }
  }
  return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

void SyncHooks() {
  if (g_typing_sound_enabled.load()) {
    EnsureFocusTrackerStarted();
    if (!g_keyboard_hook) {
      g_keyboard_hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHookProc,
                                          GetModuleHandleW(nullptr), 0);
    }
  } else if (g_keyboard_hook) {
    UnhookWindowsHookEx(g_keyboard_hook);
    g_keyboard_hook = nullptr;
    g_editor_sound_allowed.store(false);
  }

  if (g_center_click_enabled.load()) {
    if (!g_mouse_hook) {
      g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc,
                                       GetModuleHandleW(nullptr), 0);
    }
  } else if (g_mouse_hook) {
    UnhookWindowsHookEx(g_mouse_hook);
    g_mouse_hook = nullptr;
  }
}

// ---------------------------------------------------------------------------
// UI Automation chat inspection & direct SetFocus
// ---------------------------------------------------------------------------

std::wstring ToLower(std::wstring s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
  return s;
}

bool ContainsInsensitive(const std::wstring& haystack,
                         const std::wstring& needle) {
  if (needle.empty()) return false;
  return ToLower(haystack).find(ToLower(needle)) != std::wstring::npos;
}

std::wstring GetBstrString(BSTR bstr) {
  if (!bstr) return L"";
  return std::wstring(bstr, SysStringLen(bstr));
}

struct ElementInfo {
  CONTROLTYPEID control_type = 0;
  std::wstring name;
  std::wstring class_name;
  std::wstring automation_id;
  BOOL is_keyboard_focusable = FALSE;
  RECT rect{0, 0, 0, 0};
};

ElementInfo ReadElementInfo(IUIAutomationElement* elem) {
  ElementInfo info;
  if (!elem) return info;

  elem->get_CurrentControlType(&info.control_type);
  elem->get_CurrentIsKeyboardFocusable(&info.is_keyboard_focusable);
  elem->get_CurrentBoundingRectangle(&info.rect);

  BSTR bstr = nullptr;
  if (SUCCEEDED(elem->get_CurrentName(&bstr)) && bstr) {
    info.name = GetBstrString(bstr);
    SysFreeString(bstr);
  }
  bstr = nullptr;
  if (SUCCEEDED(elem->get_CurrentClassName(&bstr)) && bstr) {
    info.class_name = GetBstrString(bstr);
    SysFreeString(bstr);
  }
  bstr = nullptr;
  if (SUCCEEDED(elem->get_CurrentAutomationId(&bstr)) && bstr) {
    info.automation_id = GetBstrString(bstr);
    SysFreeString(bstr);
  }
  return info;
}

bool IsTerminalElement(const ElementInfo& info) {
  return ContainsInsensitive(info.class_name, L"xterm") ||
         ContainsInsensitive(info.name, L"terminal") ||
         ContainsInsensitive(info.name, L"powershell") ||
         ContainsInsensitive(info.name, L"cmd.exe") ||
         ContainsInsensitive(info.automation_id, L"terminal");
}

bool IsTerminalOrEditorElement(const ElementInfo& info) {
  if (IsTerminalElement(info)) return true;
  if (ContainsInsensitive(info.class_name, L"inputarea") ||
      ContainsInsensitive(info.class_name, L"monaco") ||
      ContainsInsensitive(info.name, L"editor")) {
    return true;
  }
  return false;
}

bool IsInRightChatRegion(const ElementInfo& info, const RECT& win_rect) {
  const long win_width = win_rect.right - win_rect.left;
  const long win_height = win_rect.bottom - win_rect.top;
  if (win_width <= 0 || win_height <= 0) return false;

  const long elem_width = info.rect.right - info.rect.left;
  const long elem_height = info.rect.bottom - info.rect.top;
  if (elem_width <= 40 || elem_height <= 12) return false;

  const long right_threshold = win_rect.left + static_cast<long>(win_width * 0.55);
  const long top_threshold = win_rect.top + static_cast<long>(win_height * 0.45);
  return info.rect.left >= right_threshold && info.rect.top >= top_threshold;
}

bool IsChatInputElement(const ElementInfo& info, const RECT& win_rect) {
  if (IsTerminalOrEditorElement(info)) return false;

  const bool is_text_type =
      info.control_type == UIA_EditControlTypeId ||
      info.control_type == UIA_DocumentControlTypeId;
  if (!is_text_type) return false;

  if (ContainsInsensitive(info.name, L"ask anything") ||
      ContainsInsensitive(info.name, L"chat") ||
      ContainsInsensitive(info.name, L"message") ||
      ContainsInsensitive(info.name, L"prompt") ||
      ContainsInsensitive(info.automation_id, L"chat")) {
    return true;
  }

  if (info.is_keyboard_focusable && IsInRightChatRegion(info, win_rect)) {
    return true;
  }

  return false;
}

bool IsEditorAreaElement(const ElementInfo& info, const RECT& win_rect) {
  // Never play typing sound in Antigravity Chat.
  if (IsChatInputElement(info, win_rect)) {
    return false;
  }
  // Play typing sound in Antigravity Editor or Antigravity Terminal.
  if (IsTerminalElement(info)) {
    return true;
  }
  if (ContainsInsensitive(info.class_name, L"inputarea") ||
      ContainsInsensitive(info.class_name, L"monaco") ||
      ContainsInsensitive(info.name, L"editor")) {
    return true;
  }
  const bool is_text_type =
      info.control_type == UIA_EditControlTypeId ||
      info.control_type == UIA_DocumentControlTypeId;
  if (!is_text_type) return false;

  const long win_width = win_rect.right - win_rect.left;
  if (win_width <= 0) return false;
  const long center_left = win_rect.left + static_cast<long>(win_width * 0.20);
  const long center_right = win_rect.left + static_cast<long>(win_width * 0.65);
  return info.rect.left >= center_left && info.rect.left <= center_right;
}

void EnsureFocusTrackerStarted() {
  if (g_focus_tracker_started.exchange(true)) return;
  g_focus_tracker_thread = std::thread([]() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IUIAutomation* uia = nullptr;
    CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                     IID_IUIAutomation, reinterpret_cast<void**>(&uia));

    while (true) {
      Sleep(80);
      if (!g_typing_sound_enabled.load() || !uia) {
        g_editor_sound_allowed.store(false);
        continue;
      }

      HWND fg = GetForegroundWindow();
      if (!IsAntigravityWindow(fg)) {
        g_editor_sound_allowed.store(false);
        continue;
      }

      RECT win_rect{0, 0, 0, 0};
      GetWindowRect(fg, &win_rect);

      bool allowed = false;
      IUIAutomationElement* focused = nullptr;
      if (SUCCEEDED(uia->GetFocusedElement(&focused)) && focused) {
        ElementInfo info = ReadElementInfo(focused);
        allowed = IsEditorAreaElement(info, win_rect);
        focused->Release();
      }
      g_editor_sound_allowed.store(allowed);
    }
  });
  g_focus_tracker_thread.detach();
}

flutter::EncodableMap InspectAndFocusChat(HWND target_hwnd) {
  bool already_focused = false;
  bool focused_via_uia = false;
  bool is_terminal_or_editor = false;

  RECT win_rect{0, 0, 0, 0};
  if (target_hwnd != nullptr) {
    GetWindowRect(target_hwnd, &win_rect);
  }

  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  IUIAutomation* uia = nullptr;
  HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IUIAutomation, reinterpret_cast<void**>(&uia));
  if (FAILED(hr) || !uia) {
    return flutter::EncodableMap{
        {flutter::EncodableValue("alreadyFocused"), flutter::EncodableValue(false)},
        {flutter::EncodableValue("focusedViaUia"), flutter::EncodableValue(false)},
        {flutter::EncodableValue("isTerminalOrEditor"), flutter::EncodableValue(false)},
    };
  }

  IUIAutomationElement* focused = nullptr;
  if (SUCCEEDED(uia->GetFocusedElement(&focused)) && focused) {
    ElementInfo focused_info = ReadElementInfo(focused);
    if (IsChatInputElement(focused_info, win_rect)) {
      already_focused = true;
    } else if (IsTerminalOrEditorElement(focused_info)) {
      is_terminal_or_editor = true;
    }
    focused->Release();
  }

  if (!already_focused && target_hwnd != nullptr) {
    IUIAutomationElement* root = nullptr;
    if (SUCCEEDED(uia->ElementFromHandle(target_hwnd, &root)) && root) {
      IUIAutomationCondition* edit_cond = nullptr;
      IUIAutomationCondition* doc_cond = nullptr;
      IUIAutomationCondition* or_cond = nullptr;

      VARIANT v_edit;
      v_edit.vt = VT_I4;
      v_edit.lVal = UIA_EditControlTypeId;
      uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v_edit, &edit_cond);

      VARIANT v_doc;
      v_doc.vt = VT_I4;
      v_doc.lVal = UIA_DocumentControlTypeId;
      uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v_doc, &doc_cond);

      if (edit_cond && doc_cond) {
        uia->CreateOrCondition(edit_cond, doc_cond, &or_cond);
      }

      if (or_cond) {
        IUIAutomationElementArray* matches = nullptr;
        if (SUCCEEDED(root->FindAll(TreeScope_Descendants, or_cond, &matches)) &&
            matches) {
          int count = 0;
          matches->get_Length(&count);
          const int limit = (count < 60) ? count : 60;
          for (int i = 0; i < limit; ++i) {
            IUIAutomationElement* candidate = nullptr;
            if (SUCCEEDED(matches->GetElement(i, &candidate)) && candidate) {
              ElementInfo info = ReadElementInfo(candidate);
              if (IsChatInputElement(info, win_rect)) {
                if (SUCCEEDED(candidate->SetFocus())) {
                  focused_via_uia = true;
                  candidate->Release();
                  break;
                }
              }
              candidate->Release();
            }
          }
          matches->Release();
        }
      }

      if (or_cond) or_cond->Release();
      if (edit_cond) edit_cond->Release();
      if (doc_cond) doc_cond->Release();
      root->Release();
    }
  }

  uia->Release();

  return flutter::EncodableMap{
      {flutter::EncodableValue("alreadyFocused"),
       flutter::EncodableValue(already_focused)},
      {flutter::EncodableValue("focusedViaUia"),
       flutter::EncodableValue(focused_via_uia)},
      {flutter::EncodableValue("isTerminalOrEditor"),
       flutter::EncodableValue(is_terminal_or_editor)},
  };
}

}  // namespace

void RegisterUiaFocusChannel(flutter::FlutterEngine* engine) {
  auto channel =
      std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
          engine->messenger(), "com.antigravity.autofocus/windows_uia",
          &flutter::StandardMethodCodec::GetInstance());

  g_channel_ptr = channel.get();

  channel->SetMethodCallHandler(
      [](const flutter::MethodCall<flutter::EncodableValue>& call,
         std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
        if (call.method_name() == "inspectAndFocusChat") {
          HWND target_hwnd = GetForegroundWindow();
          if (const auto* args =
                  std::get_if<flutter::EncodableMap>(call.arguments())) {
            auto it = args->find(flutter::EncodableValue("hwnd"));
            if (it != args->end()) {
              if (const auto* val = std::get_if<int64_t>(&it->second)) {
                target_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(*val));
              } else if (const auto* val32 = std::get_if<int32_t>(&it->second)) {
                target_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(*val32));
              }
            }
          }
          result->Success(flutter::EncodableValue(InspectAndFocusChat(target_hwnd)));
        } else if (call.method_name() == "configureNativeFeatures") {
          bool sound_enabled = false;
          double sound_volume = 0.7;
          bool center_click = false;
          if (const auto* args =
                  std::get_if<flutter::EncodableMap>(call.arguments())) {
            auto s_it = args->find(flutter::EncodableValue("typingSoundEnabled"));
            if (s_it != args->end()) {
              if (const auto* b = std::get_if<bool>(&s_it->second)) {
                sound_enabled = *b;
              }
            }
            auto v_it = args->find(flutter::EncodableValue("typingSoundVolume"));
            if (v_it != args->end()) {
              if (const auto* d = std::get_if<double>(&v_it->second)) {
                sound_volume = *d;
              }
            }
            auto c_it = args->find(flutter::EncodableValue("focusOnCenterClick"));
            if (c_it != args->end()) {
              if (const auto* b = std::get_if<bool>(&c_it->second)) {
                center_click = *b;
              }
            }
          }
          g_center_click_enabled.store(center_click);
          UpdateTypingSoundConfig(sound_enabled, sound_volume);
          SyncHooks();
          result->Success();
        } else if (call.method_name() == "playTestTypingSound") {
          TriggerTypingSoundAsync();
          result->Success();
        } else {
          result->NotImplemented();
        }
      });

  channel.release();
}
