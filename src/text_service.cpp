#include "text_service.hpp"
#include "localization.hpp"
#include "clipboard.hpp"
#include "text_context.hpp"

#include <objbase.h>
#include <oleauto.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#include <algorithm>
#include <iterator>
#include <limits>
#include <string_view>
#include <vector>

namespace lshift {
namespace {
using Microsoft::WRL::ComPtr;
constexpr std::size_t ReadLimit = 4096;
constexpr std::size_t ReplaceLimit = 64 * 1024;
constexpr std::size_t NativeLineLimit = 65535;
constexpr UINT CallTimeout = 200;
constexpr std::uint64_t LayoutWait = 150;

struct Guard {
    const TextRequest& request;
    const std::function<bool()>& predicate;

    [[nodiscard]] bool Current() const {
        const bool current = request.foreground != nullptr && IsWindow(request.foreground) &&
            GetForegroundWindow() == request.foreground &&
            GetTickCount64() <= request.deadline_ms && predicate && predicate();
        if (!current || request.focus == nullptr) return current;
        GUITHREADINFO info{sizeof(info)};
        const DWORD thread = GetWindowThreadProcessId(request.foreground, nullptr);
        return thread != 0 && GetGUIThreadInfo(thread, &info) && info.hwndFocus == request.focus;
    }
};

struct Layouts {
    HKL english = nullptr;
    HKL russian = nullptr;
};

[[nodiscard]] TextResult Result(TextStatus status, std::wstring detail) {
    return {status, std::move(detail)};
}

[[nodiscard]] bool ModifiersUp() noexcept {
    constexpr int keys[] = {VK_LSHIFT, VK_RSHIFT, VK_LCONTROL, VK_RCONTROL,
                            VK_LMENU, VK_RMENU, VK_LWIN, VK_RWIN};
    for (const int key : keys) {
        if ((GetAsyncKeyState(key) & 0x8000) != 0) return false;
    }
    return true;
}

[[nodiscard]] DWORD LayoutCode(HKL layout) noexcept {
    return static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(layout) & 0xFFFFFFFFULL);
}

[[nodiscard]] Layouts InstalledLayouts() {
    Layouts result;
    const int count = GetKeyboardLayoutList(0, nullptr);
    if (count <= 0 || count > 128) return result;
    std::vector<HKL> layouts(static_cast<std::size_t>(count));
    const int copied = GetKeyboardLayoutList(count, layouts.data());
    for (int index = 0; index < copied; ++index) {
        const HKL layout = layouts[static_cast<std::size_t>(index)];
        if (LayoutCode(layout) == 0x04090409UL) result.english = layout;
        if (LayoutCode(layout) == 0x04190419UL) result.russian = layout;
    }
    return result;
}

[[nodiscard]] HWND FocusedWindow(const Guard& guard) {
    if (!guard.Current()) return nullptr;
    const DWORD thread = GetWindowThreadProcessId(guard.request.foreground, nullptr);
    if (thread == 0) return nullptr;
    GUITHREADINFO info{};
    info.cbSize = static_cast<DWORD>(sizeof(info));
    if (!GetGUIThreadInfo(thread, &info)) return nullptr;
    return info.hwndFocus;
}

[[nodiscard]] bool SameNativeFocus(const Guard& guard, HWND focus) {
    return focus != nullptr && guard.Current() && IsWindow(focus) &&
        FocusedWindow(guard) == focus &&
        GetAncestor(focus, GA_ROOT) == guard.request.foreground;
}

[[nodiscard]] bool SameLayoutFocus(const Guard& guard, HWND focus) {
    if (!guard.Current()) return false;
    const HWND current = FocusedWindow(guard);
    return current == focus || (current == nullptr && focus == guard.request.foreground);
}

[[nodiscard]] bool NativeEditable(HWND window) noexcept {
    if (!IsWindowUnicode(window) || !IsWindowEnabled(window)) return false;
    SetLastError(ERROR_SUCCESS);
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    if (style == 0 && GetLastError() != ERROR_SUCCESS) return false;
    return (style & (ES_PASSWORD | ES_READONLY)) == 0;
}

[[nodiscard]] bool IsNativeClass(HWND window) noexcept {
    wchar_t buffer[256]{};
    const int length = GetClassNameW(window, buffer, static_cast<int>(std::size(buffer)));
    if (length <= 0) return false;
    constexpr const wchar_t* names[] = {
        L"Edit", L"RichEdit", L"RichEdit20W", L"RichEdit20A", L"RichEdit50W",
        L"RICHEDIT50W", L"RichEditD2DPT"
    };
    for (const wchar_t* name : names) {
        if (CompareStringOrdinal(buffer, length, name, -1, TRUE) == CSTR_EQUAL) return true;
    }
    constexpr wchar_t prefix[] = L"WindowsForms10.EDIT";
    constexpr int prefix_length = static_cast<int>(std::size(prefix) - 1);
    return length >= prefix_length &&
        CompareStringOrdinal(buffer, prefix_length, prefix, prefix_length, TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool IsPlainEdit(HWND window) noexcept {
    wchar_t name[256]{};
    const int length = GetClassNameW(window, name, static_cast<int>(std::size(name)));
    if (length <= 0) return false;
    if (CompareStringOrdinal(name, length, L"Edit", -1, TRUE) == CSTR_EQUAL) return true;
    constexpr wchar_t prefix[] = L"WindowsForms10.EDIT";
    constexpr int prefix_length = static_cast<int>(std::size(prefix) - 1);
    return length >= prefix_length &&
        CompareStringOrdinal(name, prefix_length, prefix, prefix_length, TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool Message(const Guard& guard, HWND window, UINT message,
                           WPARAM wparam, LPARAM lparam, DWORD_PTR& result) {
    if (!guard.Current()) return false;
    const auto now = GetTickCount64();
    if (now >= guard.request.deadline_ms) return false;
    const auto remaining = guard.request.deadline_ms - now;
    const UINT timeout = static_cast<UINT>(std::min<std::uint64_t>(remaining, CallTimeout));
    return SendMessageTimeoutW(window, message, wparam, lparam,
        SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_ERRORONEXIT, timeout, &result) != 0;
}

[[nodiscard]] bool ReadNativeSelection(const Guard& guard, HWND window,
                                       std::size_t& start, std::size_t& end) {
    if (!SameNativeFocus(guard, window) || !NativeEditable(window)) return false;
    DWORD sel_start = 0, sel_end = 0;
    DWORD_PTR ignored = 0;
    if (!Message(guard, window, EM_GETSEL, reinterpret_cast<WPARAM>(&sel_start),
                 reinterpret_cast<LPARAM>(&sel_end), ignored)) return false;
    if (sel_start > sel_end) return false;
    start = static_cast<std::size_t>(sel_start);
    end = static_cast<std::size_t>(sel_end);
    return SameNativeFocus(guard, window);
}

[[nodiscard]] bool ReadNativeLine(const Guard& guard, HWND window, std::size_t line,
                                  std::size_t& line_index, std::size_t& line_length,
                                  std::wstring& text) {
    DWORD_PTR raw_index = 0;
    if (!Message(guard, window, EM_LINEINDEX, static_cast<WPARAM>(line), 0, raw_index) ||
        static_cast<LRESULT>(raw_index) < 0) return false;
    DWORD_PTR raw_length = 0;
    if (!Message(guard, window, EM_LINELENGTH, static_cast<WPARAM>(raw_index), 0, raw_length) ||
        raw_length > NativeLineLimit) return false;
    line_index = static_cast<std::size_t>(raw_index);
    line_length = static_cast<std::size_t>(raw_length);
    if (line_length == 0) {
        text.clear();
        return SameNativeFocus(guard, window);
    }
    const std::size_t capacity = std::min<std::size_t>(std::max<std::size_t>(line_length + 2, 4), NativeLineLimit);
    std::vector<wchar_t> buffer(capacity, L'\0');
    buffer[0] = static_cast<wchar_t>(capacity);
    DWORD_PTR copied = 0;
    if (!Message(guard, window, EM_GETLINE, static_cast<WPARAM>(line),
                 reinterpret_cast<LPARAM>(buffer.data()), copied) ||
        copied > capacity) return false;
    text.assign(buffer.data(), static_cast<std::size_t>(copied));
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n')) text.pop_back();
    if (text.find(L'\0') != std::wstring::npos || text.find(L'\uFFFC') != std::wstring::npos) return false;
    return SameNativeFocus(guard, window);
}

struct NativeWordContext {
    std::wstring text;
    std::size_t base_cp = 0;
    std::size_t caret = 0;
    std::size_t col = 0;
};

[[nodiscard]] bool ReadNativeWordContext(const Guard& guard, HWND window, NativeWordContext& ctx) {
    std::size_t start = 0, end = 0;
    if (!ReadNativeSelection(guard, window, start, end) || start != end) return false;
    DWORD_PTR raw_line = 0;
    if (!Message(guard, window, EM_LINEFROMCHAR, static_cast<WPARAM>(start), 0, raw_line)) return false;
    std::size_t line = static_cast<std::size_t>(raw_line);
    std::size_t line_index = 0, line_length = 0;
    std::wstring text;
    if (!ReadNativeLine(guard, window, line, line_index, line_length, text) ||
        start < line_index || start - line_index > text.size()) return false;
    std::size_t col = start - line_index;
    // При мягком переносе слов (word wrap) начало слова может находиться на предыдущей визуальной строке.
    while (line > 0 && text.size() < ReadLimit) {
        const auto word = LastWord(text, col);
        if (word && word->start > 0) break;
        DWORD_PTR prev_raw_index = 0, prev_raw_length = 0;
        if (!Message(guard, window, EM_LINEINDEX, static_cast<WPARAM>(line - 1), 0, prev_raw_index) ||
            static_cast<LRESULT>(prev_raw_index) < 0 ||
            !Message(guard, window, EM_LINELENGTH, static_cast<WPARAM>(prev_raw_index), 0, prev_raw_length)) {
            return false;
        }
        const auto prev_index = static_cast<std::size_t>(prev_raw_index);
        const auto prev_length = static_cast<std::size_t>(prev_raw_length);
        if (prev_index + prev_length != line_index) break;
        std::size_t checked_index = 0, checked_length = 0;
        std::wstring prev_text;
        if (!ReadNativeLine(guard, window, line - 1, checked_index, checked_length, prev_text) ||
            checked_index != prev_index || prev_text.size() != prev_length ||
            prev_text.size() + text.size() > ReadLimit) return false;
        prev_text.append(text);
        text = std::move(prev_text);
        line_index = prev_index;
        col += prev_length;
        --line;
    }
    ctx.text = std::move(text);
    ctx.base_cp = line_index;
    ctx.caret = start;
    ctx.col = col;
    return SameNativeFocus(guard, window);
}

struct NativeState {
    std::wstring text;
    std::size_t start = 0;
    std::size_t end = 0;
};

[[nodiscard]] bool ReadNativeFullPlainEdit(const Guard& guard, HWND window, NativeState& state) {
    if (!IsPlainEdit(window) || !SameNativeFocus(guard, window) || !NativeEditable(window)) return false;
    DWORD_PTR length = 0;
    if (!Message(guard, window, WM_GETTEXTLENGTH, 0, 0, length) || length > ReplaceLimit) return false;
    std::vector<wchar_t> text(static_cast<std::size_t>(length) + 1, L'\0');
    DWORD_PTR copied = 0;
    if (!Message(guard, window, WM_GETTEXT, static_cast<WPARAM>(text.size()),
                 reinterpret_cast<LPARAM>(text.data()), copied) || copied > length) return false;
    state.text.assign(text.data(), static_cast<std::size_t>(copied));
    if (!ReadNativeSelection(guard, window, state.start, state.end)) return false;
    return state.start <= state.end && state.end <= state.text.size() &&
        SameNativeFocus(guard, window);
}

[[nodiscard]] bool SwitchLayout(const Guard& guard, HWND focus, HKL target) {
    if (!SameLayoutFocus(guard, focus) || !ModifiersUp()) return false;
    const DWORD thread = GetWindowThreadProcessId(focus, nullptr);
    if (thread == 0) return false;
    if (GetKeyboardLayout(thread) == target) return true;
    if (!PostMessageW(focus, WM_INPUTLANGCHANGEREQUEST, 0, reinterpret_cast<LPARAM>(target))) return false;
    const auto until = std::min<std::uint64_t>(guard.request.deadline_ms, GetTickCount64() + LayoutWait);
    while (SameLayoutFocus(guard, focus) && GetTickCount64() <= until) {
        if (GetKeyboardLayout(thread) == target) return true;
        Sleep(5);
    }
    return false;
}

[[nodiscard]] TextResult Toggle(const Guard& guard, HWND focus, const Layouts& layouts) {
    if (!guard.Current()) return Result(TextStatus::Stale, LocalizedText(StringId::StatusTheCommandExpired, guard.request.language));
    const DWORD thread = GetWindowThreadProcessId(focus, nullptr);
    if (thread == 0) return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusFieldThreadUnavailable, guard.request.language));
    const HKL current = GetKeyboardLayout(thread);
    const HKL target = current == layouts.english ? layouts.russian :
                       current == layouts.russian ? layouts.english : nullptr;
    if (target == nullptr) return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusUnsupportedLayout, guard.request.language));
    if (SwitchLayout(guard, focus, target)) return Result(TextStatus::Switched, LocalizedText(StringId::StatusKeyboardLayoutSwitched, guard.request.language));
    return Result(guard.Current() ? TextStatus::Failed : TextStatus::Stale,
                  LocalizedText(StringId::StatusLayoutChangeUnconfirmed, guard.request.language));
}

[[nodiscard]] TextResult Converted(const Guard& guard, HWND focus, Direction direction,
                                   const Layouts& layouts) {
    const HKL target = direction == Direction::ToRussian ? layouts.russian : layouts.english;
    if (!SwitchLayout(guard, focus, target)) {
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusTextChangedLayoutUnconfirmed, guard.request.language));
    }
    return Result(TextStatus::Converted, LocalizedText(StringId::StatusTextCorrectedKeyboardLayoutSwitched, guard.request.language));
}

[[nodiscard]] TextResult ProcessNativeWord(const Guard& guard, HWND focus,
                                           const Layouts& layouts, bool& touched) {
    NativeWordContext before;
    if (!ReadNativeWordContext(guard, focus, before)) {
        return Result(guard.Current() ? TextStatus::Unsupported : TextStatus::Stale,
                      LocalizedText(StringId::StatusCouldNotSafelyReadTheField, guard.request.language));
    }
    const auto word = LastWord(before.text, before.col);
    if (!word) return Toggle(guard, focus, layouts);
    if (word->length > ReplaceLimit || word->start > before.col ||
        word->length > before.col - word->start) {
        return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTheTextRangeIsTooLarge, guard.request.language));
    }
    const auto original = std::wstring_view(before.text).substr(word->start, word->length);
    const auto direction = DetectDirection(original,
        GetKeyboardLayout(GetWindowThreadProcessId(focus, nullptr)) == layouts.english
            ? Direction::ToRussian : Direction::ToEnglish);
    if (!direction) return Toggle(guard, focus, layouts);
    const std::wstring replacement = Convert(original, *direction);
    if (replacement == original) return Toggle(guard, focus, layouts);
    if (replacement.size() > ReplaceLimit) {
        return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTheResultExceedsTheSizeLimit, guard.request.language));
    }
    NativeWordContext current;
    if (!ReadNativeWordContext(guard, focus, current) || current.base_cp != before.base_cp ||
        current.caret != before.caret || current.col != before.col || current.text != before.text) {
        return Result(TextStatus::Stale, LocalizedText(StringId::StatusTheTextOrCursorChanged, guard.request.language));
    }
    if (!SameNativeFocus(guard, focus) || !NativeEditable(focus) || !ModifiersUp()) {
        return Result(TextStatus::Stale, LocalizedText(StringId::StatusInputConditionsChanged, guard.request.language));
    }
    const std::size_t cp_start = before.base_cp + word->start;
    const std::size_t cp_end = cp_start + word->length;
    const std::size_t trailing = before.col - (word->start + word->length);
    DWORD_PTR ignored = 0;
    touched = true;
    if (!Message(guard, focus, EM_SETSEL, static_cast<WPARAM>(cp_start),
                 static_cast<LPARAM>(cp_end), ignored)) {
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusTheSelectionChangeWasNotConfirmed, guard.request.language));
    }
    if (!Message(guard, focus, EM_REPLACESEL, TRUE,
                 reinterpret_cast<LPARAM>(replacement.c_str()), ignored)) {
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusTheReplacementWasNotConfirmed, guard.request.language));
    }
    const std::size_t expected_caret = cp_start + replacement.size();
    NativeWordContext after;
    if (!ReadNativeWordContext(guard, focus, after) || after.caret != expected_caret ||
        after.base_cp > cp_start) {
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusExpectedTextUnconfirmed, guard.request.language));
    }
    const std::size_t relative_start = cp_start - after.base_cp;
    if (relative_start > after.text.size() || replacement.size() > after.text.size() - relative_start ||
        std::wstring_view(after.text).substr(relative_start, replacement.size()) != replacement) {
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusExpectedTextUnconfirmed, guard.request.language));
    }
    if (trailing != 0) {
        const std::size_t restored_caret = expected_caret + trailing;
        if (!SameNativeFocus(guard, focus) || !NativeEditable(focus) ||
            !Message(guard, focus, EM_SETSEL, static_cast<WPARAM>(restored_caret),
                     static_cast<LPARAM>(restored_caret), ignored)) {
            return Result(TextStatus::Partial,
                          LocalizedText(StringId::StatusCursorOffsetNotRestored, guard.request.language));
        }
        std::size_t check_start = 0, check_end = 0;
        if (!ReadNativeSelection(guard, focus, check_start, check_end) ||
            check_start != restored_caret || check_end != restored_caret) {
            return Result(TextStatus::Partial,
                          LocalizedText(StringId::StatusCursorOffsetUnconfirmed, guard.request.language));
        }
    }
    return Converted(guard, focus, *direction, layouts);
}

[[nodiscard]] TextResult ProcessNative(const Guard& guard, HWND focus,
                                       const Layouts& layouts, bool& touched) {
    std::size_t start = 0, end = 0;
    if (!ReadNativeSelection(guard, focus, start, end)) {
        return Result(guard.Current() ? TextStatus::Unsupported : TextStatus::Stale,
                      LocalizedText(StringId::StatusCouldNotSafelyReadTheField, guard.request.language));
    }
    if (start == end) {
        return ProcessNativeWord(guard, focus, layouts, touched);
    }
    if (end - start > ReplaceLimit) {
        return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTheTextRangeIsTooLarge, guard.request.language));
    }
    DWORD_PTR start_line = 0, end_line = 0;
    if (!Message(guard, focus, EM_LINEFROMCHAR, static_cast<WPARAM>(start), 0, start_line) ||
        !Message(guard, focus, EM_LINEFROMCHAR, static_cast<WPARAM>(end), 0, end_line)) {
        return Result(guard.Current() ? TextStatus::Unsupported : TextStatus::Stale,
                      LocalizedText(StringId::StatusCouldNotSafelyReadTheField, guard.request.language));
    }
    if (start_line == end_line) {
        std::size_t line_index = 0, line_length = 0;
        std::wstring line_text;
        if (!ReadNativeLine(guard, focus, static_cast<std::size_t>(start_line),
                            line_index, line_length, line_text) ||
            start < line_index || end - line_index > line_text.size()) {
            return Result(guard.Current() ? TextStatus::Unsupported : TextStatus::Stale,
                          LocalizedText(StringId::StatusCouldNotSafelyReadTheField, guard.request.language));
        }
        const std::size_t offset = start - line_index;
        const std::size_t length = end - start;
        const auto original = std::wstring_view(line_text).substr(offset, length);
        const auto conversion = ConvertWords(original,
            GetKeyboardLayout(GetWindowThreadProcessId(focus, nullptr)) == layouts.english
                ? Direction::ToRussian : Direction::ToEnglish);
        const auto direction = conversion.last_direction;
        if (!direction) return Toggle(guard, focus, layouts);
        const std::wstring& replacement = conversion.text;
        if (replacement == original) return Toggle(guard, focus, layouts);
        if (replacement.size() > ReplaceLimit) {
            return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTheResultExceedsTheSizeLimit, guard.request.language));
        }
        std::wstring expected_line = line_text;
        expected_line.replace(offset, length, replacement);
        std::size_t cur_start = 0, cur_end = 0, cur_index = 0, cur_length = 0;
        std::wstring cur_text;
        if (!ReadNativeSelection(guard, focus, cur_start, cur_end) ||
            cur_start != start || cur_end != end ||
            !ReadNativeLine(guard, focus, static_cast<std::size_t>(start_line),
                            cur_index, cur_length, cur_text) ||
            cur_index != line_index || cur_text != line_text) {
            return Result(TextStatus::Stale, LocalizedText(StringId::StatusTheTextOrCursorChanged, guard.request.language));
        }
        if (!SameNativeFocus(guard, focus) || !NativeEditable(focus) || !ModifiersUp()) {
            return Result(TextStatus::Stale, LocalizedText(StringId::StatusInputConditionsChanged, guard.request.language));
        }
        DWORD_PTR ignored = 0;
        touched = true;
        if (!Message(guard, focus, EM_REPLACESEL, TRUE,
                     reinterpret_cast<LPARAM>(replacement.c_str()), ignored)) {
            return Result(TextStatus::Partial, LocalizedText(StringId::StatusTheReplacementWasNotConfirmed, guard.request.language));
        }
        std::size_t after_start = 0, after_end = 0, after_index = 0, after_length = 0;
        std::wstring after_text;
        const std::size_t expected_caret = start + replacement.size();
        if (!ReadNativeSelection(guard, focus, after_start, after_end) ||
            after_start != expected_caret || after_end != expected_caret ||
            !ReadNativeLine(guard, focus, static_cast<std::size_t>(start_line),
                            after_index, after_length, after_text) ||
            after_index != line_index || after_text != expected_line) {
            return Result(TextStatus::Partial, LocalizedText(StringId::StatusExpectedTextUnconfirmed, guard.request.language));
        }
        return Converted(guard, focus, *direction, layouts);
    }

    // Многострочное выделение в RichEdit делегируем UIA/clipboard для защиты от расхождений абзацев и объектов.
    NativeState before;
    if (!ReadNativeFullPlainEdit(guard, focus, before)) {
        return Result(guard.Current() ? TextStatus::Unsupported : TextStatus::Stale,
                      LocalizedText(StringId::StatusCouldNotSafelyReadTheField, guard.request.language));
    }
    const auto original = std::wstring_view(before.text).substr(before.start, before.end - before.start);
    const auto conversion = ConvertWords(original,
        GetKeyboardLayout(GetWindowThreadProcessId(focus, nullptr)) == layouts.english
            ? Direction::ToRussian : Direction::ToEnglish);
    const auto direction = conversion.last_direction;
    if (!direction) return Toggle(guard, focus, layouts);
    const std::wstring& replacement = conversion.text;
    if (replacement == original) return Toggle(guard, focus, layouts);
    std::wstring expected = before.text;
    expected.replace(before.start, before.end - before.start, replacement);
    if (replacement.size() > ReplaceLimit || expected.size() > ReplaceLimit) {
        return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTheResultExceedsTheSizeLimit, guard.request.language));
    }
    NativeState current;
    if (!ReadNativeFullPlainEdit(guard, focus, current) || current.text != before.text ||
        current.start != before.start || current.end != before.end) {
        return Result(TextStatus::Stale, LocalizedText(StringId::StatusTheTextOrCursorChanged, guard.request.language));
    }
    if (!SameNativeFocus(guard, focus) || !NativeEditable(focus) || !ModifiersUp()) {
        return Result(TextStatus::Stale, LocalizedText(StringId::StatusInputConditionsChanged, guard.request.language));
    }
    DWORD_PTR ignored = 0;
    touched = true;
    if (!Message(guard, focus, EM_REPLACESEL, TRUE,
                 reinterpret_cast<LPARAM>(replacement.c_str()), ignored)) {
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusTheReplacementWasNotConfirmed, guard.request.language));
    }
    NativeState after;
    const std::size_t expected_caret = before.start + replacement.size();
    if (!ReadNativeFullPlainEdit(guard, focus, after) || after.text != expected ||
        after.start != expected_caret || after.end != expected_caret) {
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusExpectedTextUnconfirmed, guard.request.language));
    }
    return Converted(guard, focus, *direction, layouts);
}

enum class FocusCheck { Ready, Forbidden, Pending };

[[nodiscard]] FocusCheck CheckCachedFocus(IUIAutomationElement* element, DWORD expected_pid) noexcept {
    int process = 0;
    BOOL focused = FALSE, enabled = FALSE, password = TRUE;
    if (FAILED(element->get_CachedProcessId(&process)) || process <= 0 ||
        static_cast<DWORD>(process) != expected_pid ||
        FAILED(element->get_CachedHasKeyboardFocus(&focused)) || !focused) {
        return FocusCheck::Pending;
    }
    if (FAILED(element->get_CachedIsEnabled(&enabled)) || !enabled ||
        FAILED(element->get_CachedIsPassword(&password)) || password) {
        return FocusCheck::Forbidden;
    }
    return FocusCheck::Ready;
}

[[nodiscard]] bool TextElementEnabled(IUIAutomationElement* element, DWORD expected_pid) noexcept {
    BOOL enabled = FALSE, password = TRUE;
    int process = 0;
    return SUCCEEDED(element->get_CurrentProcessId(&process)) &&
        process > 0 && static_cast<DWORD>(process) == expected_pid &&
        SUCCEEDED(element->get_CurrentIsEnabled(&enabled)) && enabled &&
        SUCCEEDED(element->get_CurrentIsPassword(&password)) && !password;
}

[[nodiscard]] bool ControlsFocusedElement(IUIAutomation* automation, IUIAutomationElement* candidate,
                                          IUIAutomationElement* focused) {
    VARIANT value{};
    const HRESULT status = candidate->GetCurrentPropertyValue(UIA_ControllerForPropertyId, &value);
    ComPtr<IUIAutomationElementArray> controlled;
    if (SUCCEEDED(status) && value.vt == VT_UNKNOWN && value.punkVal) {
        (void)value.punkVal->QueryInterface(IID_PPV_ARGS(&controlled));
    }
    VariantClear(&value);
    int count = 0;
    if (!controlled || FAILED(controlled->get_Length(&count)) || count == 0 || count > 16) return false;
    ComPtr<IUIAutomationTreeWalker> walker;
    if (FAILED(automation->get_RawViewWalker(&walker)) || !walker) return false;
    ComPtr<IUIAutomationElement> ancestor = focused;
    int focused_pid = 0;
    if (FAILED(focused->get_CurrentProcessId(&focused_pid))) return false;
    for (int depth = 0; depth < 8; ++depth) {
        int ancestor_pid = 0;
        if (FAILED(ancestor->get_CurrentProcessId(&ancestor_pid)) || ancestor_pid != focused_pid) return false;
        for (int index = 0; index < count; ++index) {
            ComPtr<IUIAutomationElement> target;
            if (FAILED(controlled->GetElement(index, &target)) || !target) continue;
            BOOL same = FALSE;
            if (SUCCEEDED(automation->CompareElements(target.Get(), ancestor.Get(), &same)) && same) return true;
        }
        ComPtr<IUIAutomationElement> parent;
        if (FAILED(walker->GetParentElement(ancestor.Get(), &parent)) || !parent) return false;
        ancestor = parent;
    }
    return false;
}

[[nodiscard]] bool ResolveTextElement(IUIAutomation* automation, HWND foreground, DWORD pid,
                                      ComPtr<IUIAutomationElement>& element,
                                      ComPtr<IUIAutomationTextPattern>& pattern) {
    if (SUCCEEDED(element->GetCachedPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pattern))) && pattern) {
        return true;
    }
    if (SUCCEEDED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pattern))) && pattern) {
        return true;
    }
    // aria-activedescendant отдаёт фокус доступности подсказке. Ищем единственное
    // поле с собственным фокусом либо стандартной связью ControllerFor с этой подсказкой.
    VARIANT yes{};
    yes.vt = VT_BOOL;
    yes.boolVal = VARIANT_TRUE;
    ComPtr<IUIAutomationCondition> text;
    ComPtr<IUIAutomationElement> root;
    ComPtr<IUIAutomationElementArray> matches;
    int count = 0;
    if (FAILED(automation->CreatePropertyCondition(UIA_IsTextPatternAvailablePropertyId, yes, &text)) ||
        FAILED(automation->ElementFromHandle(foreground, &root)) || !root ||
        FAILED(root->FindAll(TreeScope_Subtree, text.Get(), &matches)) || !matches ||
        FAILED(matches->get_Length(&count)) || count > 64) return false;
    ComPtr<IUIAutomationElement> found;
    ComPtr<IUIAutomationTextPattern> found_pattern;
    for (int index = 0; index < count; ++index) {
        ComPtr<IUIAutomationElement> candidate;
        ComPtr<IUIAutomationTextPattern> candidate_pattern;
        if (FAILED(matches->GetElement(index, &candidate)) || !candidate ||
            !TextElementEnabled(candidate.Get(), pid) ||
            FAILED(candidate->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&candidate_pattern))) ||
            !candidate_pattern) continue;
        BOOL focused = FALSE;
        const bool own_focus = SUCCEEDED(candidate->get_CurrentHasKeyboardFocus(&focused)) && focused;
        if (!own_focus && !ControlsFocusedElement(automation, candidate.Get(), element.Get())) continue;
        if (found) return false;
        found = std::move(candidate);
        found_pattern = std::move(candidate_pattern);
    }
    if (!found) return false;
    element = std::move(found);
    pattern = std::move(found_pattern);
    return true;
}

[[nodiscard]] bool SingleSelection(IUIAutomationTextPattern* pattern,
                                   ComPtr<IUIAutomationTextRange>& selected) noexcept {
    ComPtr<IUIAutomationTextRangeArray> selections;
    int count = 0;
    if (FAILED(pattern->GetSelection(&selections)) || !selections ||
        FAILED(selections->get_Length(&count)) || count != 1) return false;
    return SUCCEEDED(selections->GetElement(0, &selected)) && selected;
}

[[nodiscard]] bool Collapsed(IUIAutomationTextRange* range, bool& collapsed) noexcept {
    int comparison = 0;
    if (FAILED(range->CompareEndpoints(TextPatternRangeEndpoint_Start, range,
                                      TextPatternRangeEndpoint_End, &comparison))) return false;
    collapsed = comparison == 0;
    return true;
}

[[nodiscard]] bool IsComResetError(HRESULT hr) noexcept {
    return hr == RPC_E_DISCONNECTED || hr == CO_E_OBJNOTCONNECTED ||
        hr == HRESULT_FROM_WIN32(RPC_S_SERVER_UNAVAILABLE) ||
        hr == RPC_E_CANTCALLOUT_ININPUTSYNCCALL;
}

constexpr ULONG_PTR OwnInputTag = 0x4C534846UL;

[[nodiscard]] INPUT Key(WORD key, bool up = false) noexcept {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = key;
    input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(key, MAPVK_VK_TO_VSC) & 0xFF);
    input.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    if (key == VK_LEFT || key == VK_RIGHT) input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    input.ki.dwExtraInfo = OwnInputTag;
    return input;
}

[[nodiscard]] INPUT UnicodeKey(wchar_t character, bool up = false) noexcept {
    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = 0;
    input.ki.wScan = static_cast<WORD>(character);
    input.ki.dwFlags = KEYEVENTF_UNICODE | (up ? KEYEVENTF_KEYUP : 0);
    input.ki.dwExtraInfo = OwnInputTag;
    return input;
}

void ReleaseOwnCopyKeys() noexcept {
    INPUT release[]{Key(VK_LEFT, true), Key('C', true), Key(VK_LSHIFT, true), Key(VK_LCONTROL, true)};
    (void)SendInput(static_cast<UINT>(std::size(release)), release, sizeof(INPUT));
}

[[nodiscard]] bool CopySelection() noexcept {
    INPUT inputs[]{Key(VK_LCONTROL), Key('C'), Key('C', true), Key(VK_LCONTROL, true)};
    constexpr UINT count = static_cast<UINT>(std::size(inputs));
    const UINT sent = SendInput(count, inputs, sizeof(INPUT));
    if (sent != count && sent != 0) ReleaseOwnCopyKeys();
    return sent == count;
}

[[nodiscard]] TextResult SubmitEdit(const Guard& guard, HWND focus, Direction direction,
                                    const Layouts& layouts, const std::function<bool()>& confirm,
                                    std::size_t erase_count = 0,
                                    std::wstring_view replacement = {}) {
    std::vector<INPUT> keys;
    keys.reserve(erase_count * 2 + replacement.size() * 2 + 4);
    for (std::size_t index = 0; index < erase_count; ++index) {
        keys.push_back(Key(VK_BACK));
        keys.push_back(Key(VK_BACK, true));
    }
    if (erase_count != 0) {
        // KEYEVENTF_UNICODE не зависит от текущей раскладки и Caps Lock и не генерирует WM_INPUT.
        for (const wchar_t character : replacement) {
            keys.push_back(UnicodeKey(character));
            keys.push_back(UnicodeKey(character, true));
        }
    } else {
        keys.push_back(Key(VK_LCONTROL));
        keys.push_back(Key('V'));
        keys.push_back(Key('V', true));
        keys.push_back(Key(VK_LCONTROL, true));
    }
    if (!confirm() || !guard.Current() || !ModifiersUp()) {
        return Result(TextStatus::Stale, LocalizedText(StringId::StatusContextChangedBeforeCorrection, guard.request.language));
    }
    const UINT sent = SendInput(static_cast<UINT>(keys.size()), keys.data(), sizeof(INPUT));
    if (sent != keys.size()) {
        if (sent != 0) {
            if (erase_count != 0) {
                INPUT release = keys[sent - 1];
                if ((release.ki.dwFlags & KEYEVENTF_KEYUP) == 0) {
                    release.ki.dwFlags |= KEYEVENTF_KEYUP;
                    (void)SendInput(1, &release, sizeof(INPUT));
                }
            } else {
                INPUT release[]{Key('V', true), Key(VK_LCONTROL, true)};
                (void)SendInput(static_cast<UINT>(std::size(release)), release, sizeof(INPUT));
            }
        }
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusPasteCommandIncomplete, guard.request.language));
    }
    // Вставку уже нельзя отменить. Новый набор в том же окне не отменяет смену языка;
    // смена foreground, HWND фокуса, модификаторы и общий deadline всё ещё проверяются.
    const std::function<bool()> keep_layout = [] { return true; };
    const Guard layout_guard{guard.request, keep_layout};
    const auto until = std::min<std::uint64_t>(guard.request.deadline_ms, GetTickCount64() + 50);
    while (SameLayoutFocus(layout_guard, focus) && !ModifiersUp() && GetTickCount64() < until) Sleep(2);
    const HKL target = direction == Direction::ToRussian ? layouts.russian : layouts.english;
    if (!SwitchLayout(layout_guard, focus, target)) {
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusPasteSentLayoutUnconfirmed, guard.request.language));
    }
    // SendInput подтверждает приём команды системой, но не изменение внутреннего текста редактора.
    return Result(TextStatus::Submitted, erase_count != 0 ? LocalizedText(StringId::StatusCorrectionCommandSentKeyboardLayoutSwitched, guard.request.language) :
                  LocalizedText(StringId::StatusPasteSentKeyboardLayoutSwitched, guard.request.language));
}

// Перед следующей командой подтверждаем применение уже отправленного ввода.
[[nodiscard]] TextResult WaitForAppliedText(const Guard& guard, TextResult result,
                                            const std::function<bool()>& applied) {
    if (result.status != TextStatus::Submitted) return result;
    while (guard.Current()) {
        if (applied()) return result;
        Sleep(4);
    }
    if (GetTickCount64() > guard.request.deadline_ms)
        return Result(TextStatus::Partial, LocalizedText(StringId::StatusExpectedTextUnconfirmed, guard.request.language));
    return result;
}

[[nodiscard]] TextResult ProcessWord(const Guard& guard, HWND focus, const Layouts& layouts,
                                     std::wstring_view prefix, wchar_t following, bool prefix_complete,
                                     const std::function<bool(std::wstring_view, std::wstring_view)>& confirm,
                                     bool& touched, bool& definitive_reject) {
    const auto toggle = [&] {
        if (confirm({}, prefix)) return Toggle(guard, focus, layouts);
        definitive_reject = true;
        return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTextNotConfirmedEditable, guard.request.language));
    };
    const auto word = LastWord(prefix, prefix.size());
    if (!word) return toggle();
    const HKL layout = GetKeyboardLayout(GetWindowThreadProcessId(focus, nullptr));
    const std::size_t erase_count = prefix.size() - word->start;
    if ((word->start == 0 && !prefix_complete) || erase_count > ReadLimit) {
        definitive_reject = true;
        return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTheTextRangeIsTooLarge, guard.request.language));
    }
    const auto original = prefix.substr(word->start, word->length);
    const auto direction = DetectDirection(original,
        layout == layouts.english ? Direction::ToRussian : Direction::ToEnglish);
    if (!direction) return toggle();
    // Парные символы могут удаляться редактором вместе с символом справа от курсора.
    // В таком контексте количество Backspace не доказывает безопасный диапазон удаления.
    constexpr std::wstring_view opening = L"([{\"'";
    constexpr std::wstring_view closing = L")]}\"'";
    const auto pair = closing.find(following);
    if (following != L'\0' && pair != std::wstring_view::npos) {
        const wchar_t opener = following == L')' ? L'(' : following == L']' ? L'[' :
            following == L'}' ? L'{' : following;
        if (opening.find(opener) != std::wstring_view::npos &&
            prefix.substr(word->start).find(opener) != std::wstring_view::npos) {
            definitive_reject = true;
            return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusPairedCharacters, guard.request.language));
        }
    }
    std::wstring replacement = Convert(original, *direction);
    replacement.append(prefix.substr(word->start + word->length));
    const auto confirm_edit = [&] { return confirm(prefix.substr(word->start), prefix); };
    if (erase_count == 0 || !ModifiersUp()) {
        return Result(TextStatus::Stale, LocalizedText(StringId::StatusTheTextOrInputPositionChanged, guard.request.language));
    }
    touched = true;
    TextResult result = SubmitEdit(guard, focus, *direction, layouts, confirm_edit, erase_count, replacement);
    std::wstring expected_prefix(prefix.substr(0, word->start));
    expected_prefix.append(replacement);
    return WaitForAppliedText(guard, std::move(result), [&] { return confirm({}, expected_prefix); });
}
} // namespace

struct TextSession::Impl {
    ComPtr<IUIAutomation> automation;
    ComPtr<IUIAutomationCacheRequest> focus_cache;

    void Reset() noexcept {
        focus_cache.Reset();
        automation.Reset();
    }

    [[nodiscard]] bool Ensure() noexcept {
        if (automation && focus_cache) return true;
        Reset();
        HRESULT status = CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                                          IID_PPV_ARGS(&automation));
        if (FAILED(status)) {
            status = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&automation));
        }
        if (FAILED(status) || !automation) {
            Reset();
            return false;
        }
        ComPtr<IUIAutomation2> timed;
        if (FAILED(automation.As(&timed)) || FAILED(timed->put_AutoSetFocus(FALSE)) ||
            FAILED(timed->put_ConnectionTimeout(CallTimeout)) ||
            FAILED(timed->put_TransactionTimeout(CallTimeout))) {
            Reset();
            return false;
        }
        if (FAILED(automation->CreateCacheRequest(&focus_cache)) || !focus_cache ||
            FAILED(focus_cache->AddProperty(UIA_ProcessIdPropertyId)) ||
            FAILED(focus_cache->AddProperty(UIA_IsEnabledPropertyId)) ||
            FAILED(focus_cache->AddProperty(UIA_IsPasswordPropertyId)) ||
            FAILED(focus_cache->AddProperty(UIA_HasKeyboardFocusPropertyId)) ||
            FAILED(focus_cache->AddProperty(UIA_IsTextPatternAvailablePropertyId)) ||
            FAILED(focus_cache->AddPattern(UIA_TextPatternId))) {
            Reset();
            return false;
        }
        return true;
    }

    [[nodiscard]] HRESULT GetFocusedCached(ComPtr<IUIAutomationElement>& element) noexcept {
        element.Reset();
        if (!Ensure()) return E_FAIL;
        HRESULT hr = automation->GetFocusedElementBuildCache(focus_cache.Get(), &element);
        if (FAILED(hr) && IsComResetError(hr)) {
            Reset();
            if (Ensure()) {
                hr = automation->GetFocusedElementBuildCache(focus_cache.Get(), &element);
            }
        }
        return hr;
    }

    [[nodiscard]] bool SameElement(const Guard& guard, IUIAutomationElement* element, DWORD pid,
                                   IUIAutomationElement* focus_proxy) {
        if (!guard.Current() || !automation) return false;
        ComPtr<IUIAutomationElement> current;
        BOOL same = FALSE;
        if (FAILED(GetFocusedCached(current)) || !current ||
            CheckCachedFocus(current.Get(), pid) != FocusCheck::Ready ||
            FAILED(automation->CompareElements(element, current.Get(), &same))) return false;
        if (same) return guard.Current();
        if (!TextElementEnabled(element, pid)) return false;
        ComPtr<IUIAutomationTextPattern> current_text;
        if (SUCCEEDED(current->GetCachedPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&current_text))) && current_text) {
            return false;
        }
        BOOL same_proxy = FALSE, field_focused = FALSE;
        if (SUCCEEDED(automation->CompareElements(focus_proxy, current.Get(), &same_proxy)) && same_proxy &&
            SUCCEEDED(element->get_CurrentHasKeyboardFocus(&field_focused)) && field_focused) return guard.Current();
        return ControlsFocusedElement(automation.Get(), element, current.Get()) && guard.Current();
    }

    [[nodiscard]] bool WaitModifiers(const Guard& guard, IUIAutomationElement* element, DWORD pid,
                                     IUIAutomationElement* focus_proxy) {
        const auto until = std::min<std::uint64_t>(guard.request.deadline_ms, GetTickCount64() + 50);
        do {
            if (!SameElement(guard, element, pid, focus_proxy)) return false;
            if (ModifiersUp()) return true;
            Sleep(2);
        } while (GetTickCount64() < until);
        return false;
    }

    [[nodiscard]] TextResult ProcessAutomation(const Guard& guard, const Layouts& layouts,
                                               bool& touched, bool& definitive_reject) {
        if (!guard.Current()) return Result(TextStatus::Stale, LocalizedText(StringId::StatusTheCommandExpired, guard.request.language));
        if (!Ensure()) return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusUiAutomationIsUnavailable, guard.request.language));
        const HWND native_focus = FocusedWindow(guard);
        const HWND focus = native_focus != nullptr ? native_focus : guard.request.foreground;
        DWORD pid = 0;
        if (GetWindowThreadProcessId(focus, &pid) == 0 || pid == 0) {
            return Result(TextStatus::Stale, LocalizedText(StringId::StatusTheTargetWindowIsUnavailable, guard.request.language));
        }
        ComPtr<IUIAutomationElement> element;
        const auto focus_until = std::min<std::uint64_t>(guard.request.deadline_ms, GetTickCount64() + 300);
        for (;;) {
            element.Reset();
            if (!guard.Current()) return Result(TextStatus::Stale, LocalizedText(StringId::StatusTheCommandExpired, guard.request.language));
            if (SUCCEEDED(GetFocusedCached(element)) && element) {
                const FocusCheck state = CheckCachedFocus(element.Get(), pid);
                if (state == FocusCheck::Ready) break;
                if (state == FocusCheck::Forbidden) {
                    definitive_reject = true;
                    return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusFocusNotTextField, guard.request.language));
                }
            }
            if (GetTickCount64() >= focus_until) {
                return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusFocusNotTextField, guard.request.language));
            }
            Sleep(15);
        }
        const ComPtr<IUIAutomationElement> focus_proxy = element;
        ComPtr<IUIAutomationTextPattern> pattern;
        ComPtr<IUIAutomationTextRange> document, selection;
        if (!ResolveTextElement(automation.Get(), guard.request.foreground, pid, element, pattern) || !pattern) {
            return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTextNotConfirmedEditable, guard.request.language));
        }
        bool collapsed = false;
        if (!SingleSelection(pattern.Get(), selection) || !Collapsed(selection.Get(), collapsed)) {
            return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusSelectionUnavailable, guard.request.language));
        }
        // GetSelection может актуализировать accessibility-дерево. Берём границы после него.
        if (FAILED(pattern->get_DocumentRange(&document)) || !document) {
            return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTheEditableFieldBoundariesAreUnavailable, guard.request.language));
        }
        if (collapsed) {
            AutomationContext context;
            if (!ReadAutomationContext(document.Get(), selection.Get(), context)) {
                return {TextStatus::Unsupported, ContextFailure(static_cast<int>(context.stage), context.status, guard.request.language)};
            }
            const auto word = LastWord(context.prefix, context.prefix.size());
            const std::wstring_view candidate_text = word ? std::wstring_view(context.prefix).substr(word->start) : std::wstring_view{};
            if (!WritableAutomationTarget(document.Get(), selection.Get(), candidate_text, context.logical_eof)) {
                definitive_reject = true;
                return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTextNotConfirmedEditable, guard.request.language));
            }
            const auto confirm = [&](std::wstring_view target, std::wstring_view expected_prefix) {
                ComPtr<IUIAutomationTextRange> current, current_document;
                bool is_collapsed = false;
                AutomationContext after;
                return SameElement(guard, element.Get(), pid, focus_proxy.Get()) &&
                    SingleSelection(pattern.Get(), current) && Collapsed(current.Get(), is_collapsed) &&
                    is_collapsed && SUCCEEDED(pattern->get_DocumentRange(&current_document)) &&
                    ReadAutomationContext(current_document.Get(), current.Get(), after) &&
                    after.prefix == expected_prefix && after.following == context.following &&
                    WritableAutomationTarget(current_document.Get(), current.Get(), target, after.logical_eof);
            };
            return ProcessWord(guard, focus, layouts, context.prefix, context.following, context.prefix_complete,
                               confirm, touched, definitive_reject);
        }
        if (!WritableAutomationTarget(document.Get(), selection.Get())) {
            definitive_reject = true;
            return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusTextNotConfirmedEditable, guard.request.language));
        }
        const auto confirm_selection = [&] {
            ComPtr<IUIAutomationTextRange> current, current_document;
            BOOL same = FALSE;
            return SameElement(guard, element.Get(), pid, focus_proxy.Get()) &&
                SingleSelection(pattern.Get(), current) &&
                SUCCEEDED(selection->Compare(current.Get(), &same)) && same &&
                SUCCEEDED(pattern->get_DocumentRange(&current_document)) &&
                WritableAutomationTarget(current_document.Get(), current.Get());
        };
        if (!SameElement(guard, element.Get(), pid, focus_proxy.Get()) || !ModifiersUp()) {
            return Result(TextStatus::Stale, LocalizedText(StringId::StatusCopyConditionsChanged, guard.request.language));
        }
        if (!WriteClipboardText(guard.request.clipboard_owner, L"")) {
            return Result(TextStatus::Failed, LocalizedText(StringId::StatusCouldNotPrepareTheClipboardText, guard.request.language));
        }
        const DWORD sentinel_sequence = GetClipboardSequenceNumber();
        if (!SameElement(guard, element.Get(), pid, focus_proxy.Get()) || !ModifiersUp()) {
            return Result(TextStatus::Stale, LocalizedText(StringId::StatusCopyConditionsChanged, guard.request.language));
        }
        touched = true;
        if (!CopySelection()) return Result(TextStatus::Partial, LocalizedText(StringId::StatusCopyCommandIncomplete, guard.request.language));
        std::wstring original;
        bool copied = false;
        const auto copy_until = std::min<std::uint64_t>(guard.request.deadline_ms, GetTickCount64() + 300);
        do {
            if (!SameElement(guard, element.Get(), pid, focus_proxy.Get())) {
                return Result(TextStatus::Partial, LocalizedText(StringId::StatusFocusChangedAfterCopyingFurtherActions, guard.request.language));
            }
            if (ReadCopiedText(guard.request.clipboard_owner, pid, sentinel_sequence, original)) { copied = true; break; }
            Sleep(5);
        } while (GetTickCount64() < copy_until);
        if (!copied) {
            return Result(TextStatus::Partial, LocalizedText(StringId::StatusCopyUnconfirmed, guard.request.language));
        }
        const auto conversion = ConvertWords(original,
            GetKeyboardLayout(GetWindowThreadProcessId(focus, nullptr)) == layouts.english
                ? Direction::ToRussian : Direction::ToEnglish);
        const auto direction = conversion.last_direction;
        if (!direction) return Toggle(guard, focus, layouts);
        const std::wstring& replacement = conversion.text;
        if (replacement == original) return Toggle(guard, focus, layouts);
        if (replacement.empty() || replacement.size() > ReplaceLimit) {
            return Result(TextStatus::Partial, LocalizedText(StringId::StatusCopiedTextTooLarge, guard.request.language));
        }
        if (!WaitModifiers(guard, element.Get(), pid, focus_proxy.Get()) ||
            !WriteClipboardText(guard.request.clipboard_owner, replacement)) {
            return Result(TextStatus::Partial, LocalizedText(StringId::StatusCouldNotPreparePasteTextUnchanged, guard.request.language));
        }
        const DWORD paste_sequence = GetClipboardSequenceNumber();
        if (!SameElement(guard, element.Get(), pid, focus_proxy.Get()) || !ModifiersUp() ||
            GetClipboardOwner() != guard.request.clipboard_owner || GetClipboardSequenceNumber() != paste_sequence) {
            return Result(TextStatus::Partial, LocalizedText(StringId::StatusPasteConditionsChangedTextUnchanged, guard.request.language));
        }
        TextResult result = SubmitEdit(guard, focus, *direction, layouts, confirm_selection);
        constexpr std::size_t ConfirmTailLimit = 128;
        const std::wstring_view expected_tail = std::wstring_view(replacement).substr(
            replacement.size() > ConfirmTailLimit ? replacement.size() - ConfirmTailLimit : 0);
        return WaitForAppliedText(guard, std::move(result), [&] {
            ComPtr<IUIAutomationTextRange> current, current_document;
            bool collapsed_now = false;
            AutomationContext after;
            return SameElement(guard, element.Get(), pid, focus_proxy.Get()) &&
                SingleSelection(pattern.Get(), current) && Collapsed(current.Get(), collapsed_now) && collapsed_now &&
                SUCCEEDED(pattern->get_DocumentRange(&current_document)) &&
                ReadAutomationContext(current_document.Get(), current.Get(), after) && after.prefix.ends_with(expected_tail);
        });
    }
};

TextSession::TextSession() : impl_(std::make_unique<Impl>()) {}
TextSession::~TextSession() = default;
void TextSession::Reset() noexcept {
    if (impl_) impl_->Reset();
}

TextResult TextSession::Process(const TextRequest& request, const std::function<bool()>& is_current) {
    bool touched = false;
    try {
        const Guard guard{request, is_current};
        if (!guard.Current()) return Result(TextStatus::Stale, LocalizedText(StringId::StatusTheCommandExpired, request.language));
        const Layouts layouts = InstalledLayouts();
        if (layouts.english == nullptr || layouts.russian == nullptr) {
            return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusRequiredLayoutsUnavailable, request.language));
        }
        const HWND focus = FocusedWindow(guard);
        const HWND layout_window = focus != nullptr ? focus : request.foreground;
        const DWORD thread = GetWindowThreadProcessId(layout_window, nullptr);
        const HKL current = thread != 0 ? GetKeyboardLayout(thread) : nullptr;
        if (current != layouts.english && current != layouts.russian) {
            return Result(TextStatus::Unsupported, LocalizedText(StringId::StatusUnsupportedLayout, request.language));
        }
        if (focus != nullptr && IsNativeClass(focus)) {
            TextResult native = ProcessNative(guard, focus, layouts, touched);
            if (native.status != TextStatus::Unsupported || touched ||
                !SameNativeFocus(guard, focus) || !NativeEditable(focus)) return native;
            // Неподтверждённые native-смещения допускают проверку UIA, запрет редактирования — нет.
        }
        bool definitive_reject = false;
        TextResult result = impl_->ProcessAutomation(guard, layouts, touched, definitive_reject);
        // Одна повторная попытка допустима только при временном сбое до отправки любых изменений.
        if (!touched && !definitive_reject && guard.Current() &&
            (result.status == TextStatus::Unsupported || result.status == TextStatus::Stale)) {
            Sleep(15);
            if (guard.Current()) result = impl_->ProcessAutomation(guard, layouts, touched, definitive_reject);
        }
        return result;
    } catch (...) {
        return Result(touched ? TextStatus::Partial : TextStatus::Failed,
                      LocalizedText(StringId::StatusOperationUnconfirmed, request.language));
    }
}

TextResult ProcessText(const TextRequest& request, const std::function<bool()>& is_current) {
    TextSession session;
    return session.Process(request, is_current);
}
} // namespace lshift
