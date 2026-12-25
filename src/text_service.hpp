#pragma once
#include "core.hpp"
#include <windows.h>
#include <functional>
#include <memory>
#include <string>

namespace lshift {
struct TextRequest {
    HWND foreground = nullptr;
    std::uint64_t deadline_ms = 0;
    HWND clipboard_owner = nullptr;
    bool caps_active = false;
    HWND focus = nullptr;
    UiLanguage language = UiLanguage::English;
};
enum class TextStatus { Converted, Switched, Unsupported, Stale, Failed, Partial, Submitted };
struct TextResult {
    TextStatus status = TextStatus::Unsupported;
    std::wstring detail;
};
// Постоянная сессия COM MTA worker: переиспользует IUIAutomation и CacheRequest.
// Обязательно уничтожить или сбросить Reset() до CoUninitialize() на том же потоке.
class TextSession {
public:
    TextSession();
    ~TextSession();
    TextSession(const TextSession&) = delete;
    TextSession& operator=(const TextSession&) = delete;
    void Reset() noexcept;
    [[nodiscard]] TextResult Process(const TextRequest& request,
                                     const std::function<bool()>& is_current);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
// Вызывается только на COM MTA worker; предикат запрещает устаревшие операции.
[[nodiscard]] TextResult ProcessText(const TextRequest& request,
                                     const std::function<bool()>& is_current);
}
