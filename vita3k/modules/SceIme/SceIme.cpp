// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <module/module.h>

#include <ime/functions.h>
#include <ime/types.h>
#include <kernel/state.h>

#include <algorithm>
#include <mutex>

#include <util/lock_and_find.h>

#if defined(__ANDROID__) || defined(__SWITCH__)
#include <ime/keyboard.h>
#endif

#include <util/tracy.h>
TRACY_MODULE_NAME(SceIme);

EXPORT(void, SceImeEventHandler, Ptr<void> arg, const SceImeEvent *e) {
    TRACY_FUNC(SceImeEventHandler, arg, e);
    if (!e)
        return;
    Address handler = 0;
    {
        std::lock_guard lock(emuenv.ime.mutex);
        handler = emuenv.ime.param.handler.address();
    }
    if (!handler)
        return;
    Ptr<SceImeEvent> e1 = Ptr<SceImeEvent>(alloc(emuenv.mem, sizeof(SceImeEvent), "ime2"));
    SceImeEvent *const e1_ptr = e1.get(emuenv.mem);
    if (!e1_ptr)
        return;
    memcpy(e1_ptr, e, sizeof(SceImeEvent));
    if (auto thread = emuenv.kernel.get_thread(thread_id))
        thread->call_guest(handler, { arg.address(), e1.address() });
    free(emuenv.mem, e1.address());
}

EXPORT(SceInt32, sceImeClose) {
    TRACY_FUNC(sceImeClose);
    Address input_buf = 0;
    {
        std::lock_guard lock(emuenv.ime.mutex);
        emuenv.ime.state = false;
        emuenv.ime.event_id = SCE_IME_EVENT_OPEN;
        emuenv.ime.queued_event_id = SCE_IME_EVENT_OPEN;
        input_buf = emuenv.ime.param.inputTextBuffer.address();
        emuenv.ime.param.inputTextBuffer = Ptr<SceWChar16>();
    }

    if (input_buf)
        free(emuenv.mem, input_buf);

#if defined(__ANDROID__) || defined(__SWITCH__)
    ime::set_keyboard_active(false);
#endif

    return 0;
}

EXPORT(SceInt32, sceImeOpen, SceImeParam *param) {
    TRACY_FUNC(sceImeOpen, param);
    if (!param)
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);
    if (param->maxTextLength > SCE_IME_MAX_TEXT_LENGTH)
        return RET_ERROR(SCE_IME_ERROR_INVALID_PARAM);

    const SceImeParam new_param = *param;
    const SceWChar16 *const initial_ptr = new_param.initialText ? new_param.initialText.get(emuenv.mem) : nullptr;
    const std::u16string initial_str = initial_ptr ? reinterpret_cast<const char16_t *>(initial_ptr) : u"";
    // In UTF-16 characters, not bytes: half the size overflowed the guest heap.
    // From Vita3K-Plus (nckstwrt).
    const Address new_buf_addr = alloc(emuenv.mem, (SCE_IME_MAX_PREEDIT_LENGTH + new_param.maxTextLength + 1) * sizeof(SceWChar16), "ime_str");
    if (!new_buf_addr)
        return RET_ERROR(SCE_IME_ERROR_NO_MEMORY);

    Address old_buf_addr = 0;
    {
        std::lock_guard lock(emuenv.ime.mutex);
        if (emuenv.ime.state) {
            free(emuenv.mem, new_buf_addr);
            return RET_ERROR(SCE_IME_ERROR_ALREADY_OPENED);
        }
        old_buf_addr = emuenv.ime.param.inputTextBuffer.address();
        emuenv.ime.caps_level = 0;
        emuenv.ime.caretIndex = 0;
        emuenv.ime.edit_text = {};
        emuenv.ime.enter_label.clear();
        emuenv.ime.str = initial_str;
        emuenv.ime.param = new_param;

        switch (emuenv.ime.param.enterLabel) {
        case SCE_IME_ENTER_LABEL_DEFAULT:
            emuenv.ime.enter_label = "Enter";
            break;
        case SCE_IME_ENTER_LABEL_SEND:
            emuenv.ime.enter_label = "Send";
            break;
        case SCE_IME_ENTER_LABEL_SEARCH:
            emuenv.ime.enter_label = "Search";
            break;
        case SCE_IME_ENTER_LABEL_GO:
            emuenv.ime.enter_label = "Go";
            break;
        default: break;
        }

        emuenv.ime.edit_text.str = emuenv.ime.param.inputTextBuffer;
        emuenv.ime.param.inputTextBuffer = Ptr<SceWChar16>(new_buf_addr);
        if (!emuenv.ime.str.empty())
            emuenv.ime.caretIndex = emuenv.ime.edit_text.caretIndex = emuenv.ime.edit_text.preeditIndex = static_cast<SceUInt32>(emuenv.ime.str.length());
        else
            emuenv.ime.caps_level = 1;

        emuenv.ime.event_id = SCE_IME_EVENT_OPEN;
        emuenv.ime.queued_event_id = SCE_IME_EVENT_OPEN;
        emuenv.ime.state = true;
    }

    if (old_buf_addr)
        free(emuenv.mem, old_buf_addr);

#if defined(__ANDROID__) || defined(__SWITCH__)
    ime::set_keyboard_active(true);
#endif

    return 0;
}

// The setters store what they are given and queue the event; sceImeUpdate
// delivers it, with only that event's member of the union filled. Calling the
// game's handler from inside a setter (with an event id never set) and writing
// the caret over the text are gone. From Vita3K-Plus (nckstwrt).
EXPORT(SceInt32, sceImeSetCaret, const SceImeCaret *caret) {
    TRACY_FUNC(sceImeSetCaret, caret);
    if (!caret)
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);

    std::lock_guard lock(emuenv.ime.mutex);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    emuenv.ime.caretIndex = caret->index;
    emuenv.ime.edit_text.caretIndex = caret->index;
    emuenv.ime.queue_event(SCE_IME_EVENT_UPDATE_CARET);

    return 0;
}

EXPORT(SceInt32, sceImeSetPreeditGeometry, const SceImePreeditGeometry *preedit) {
    TRACY_FUNC(sceImeSetPreeditGeometry, preedit);
    if (!preedit)
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);

    std::lock_guard lock(emuenv.ime.mutex);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    emuenv.ime.preedit_rect.x = preedit->x;
    emuenv.ime.preedit_rect.y = preedit->y;
    emuenv.ime.preedit_rect.height = preedit->height;
    emuenv.ime.queue_event(SCE_IME_EVENT_CHANGE_SIZE);

    return 0;
}

EXPORT(SceInt32, sceImeSetText, const SceWChar16 *text, SceUInt32 length) {
    TRACY_FUNC(sceImeSetText, text, length);
    if (!text)
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);

    std::lock_guard lock(emuenv.ime.mutex);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    if (length > emuenv.ime.param.maxTextLength)
        return RET_ERROR(SCE_IME_ERROR_INVALID_PARAM);

    std::u16string new_text;
    new_text.reserve(length);
    for (SceUInt32 i = 0; i < length; i++) {
        const char16_t c = static_cast<char16_t>(text[i]);
        if (c == 0x0A || c == 0x0D || (c >= 0xD800 && c <= 0xDFFF))
            return RET_ERROR(SCE_IME_ERROR_INVALID_TEXT);
        if (c == 0)
            break;
        new_text.push_back(c);
    }

    emuenv.ime.str = std::move(new_text);
    emuenv.ime.caretIndex = static_cast<uint32_t>(new_text.length());
    emuenv.ime.edit_text.caretIndex = emuenv.ime.caretIndex;
    emuenv.ime.edit_text.preeditIndex = emuenv.ime.caretIndex;
    emuenv.ime.edit_text.preeditLength = 0;
    emuenv.ime.edit_text.editIndex = 0;
    emuenv.ime.edit_text.editLengthChange = 0;
    emuenv.ime.queue_event(SCE_IME_EVENT_UPDATE_TEXT);

    return 0;
}

EXPORT(SceInt32, sceImeUpdate) {
    TRACY_FUNC(sceImeUpdate);

    // Copied under the lock, which is released before the game's handler runs:
    // the handler may call the setters above, which take it.
    uint32_t event_id;
    SceImeEditText text{};
    SceImeRect rect{};
    std::u16string str;
    uint32_t caret = 0;
    uint32_t max_length = 0;
    Ptr<void> arg{};
    {
        std::lock_guard lock(emuenv.ime.mutex);
        if (!emuenv.ime.state)
            return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
        if (emuenv.ime.event_id == SCE_IME_EVENT_OPEN)
            return 0;
        event_id = emuenv.ime.event_id;
        emuenv.ime.event_id = emuenv.ime.queued_event_id;
        emuenv.ime.queued_event_id = SCE_IME_EVENT_OPEN;
        text = emuenv.ime.edit_text;
        rect = emuenv.ime.preedit_rect;
        str = emuenv.ime.str;
        caret = emuenv.ime.caretIndex;
        max_length = emuenv.ime.param.maxTextLength;
        arg = emuenv.ime.param.arg;
    }

    // The game's own buffer holds its text (at most maxTextLength characters).
    if (SceWChar16 *const game_text = text.str.get(emuenv.mem)) {
        const size_t count = std::min<size_t>(str.length(), max_length);
        memcpy(game_text, str.c_str(), count * sizeof(SceWChar16));
        game_text[count] = 0;
    }

    Ptr<SceImeEvent> event = Ptr<SceImeEvent>(alloc(emuenv.mem, sizeof(SceImeEvent), "ime_event"));
    SceImeEvent *e = event.get(emuenv.mem);
    if (!e)
        return RET_ERROR(SCE_IME_ERROR_NO_MEMORY);
    memset(e, 0, sizeof(*e));
    e->id = event_id;
    switch (event_id) {
    case SCE_IME_EVENT_UPDATE_CARET:
        e->param.caretIndex = caret;
        break;
    case SCE_IME_EVENT_CHANGE_SIZE:
        e->param.rect = rect;
        break;
    default:
        e->param.text = text;
        break;
    }
    CALL_EXPORT(SceImeEventHandler, arg, e);
    free(emuenv.mem, event.address());

    return 0;
}
