#include "clip_cursor_state.h"

#include <cstdio>

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "clip_cursor_state_test FAILED (%d): %s\n", code, msg);
    return code;
}

} // namespace

int main() {
    using namespace edpe;

    ClipCursorState state;
    ClipRect out{};

    // 1. Fresh state has no saved rect to restore.
    if (state.hasGameRect() || state.takeRestoreRect(true, &out)) {
        return fail(1, "Fresh state must not restore a clip rect");
    }

    // 2. Game clips cursor while menu is closed -> forwarded and saved.
    const ClipRect clientRect{1920, 0, 4480, 1440};
    if (!state.onGameClipCursor(&clientRect, false)) {
        return fail(2, "Game ClipCursor while menu closed must be forwarded");
    }
    if (!state.hasGameRect()) {
        return fail(3, "Valid game ClipCursor rect must be recorded");
    }

    // 3. Closing menu while game is foreground restores the saved rect.
    if (!state.takeRestoreRect(true, &out) || out != clientRect) {
        return fail(4, "Closing menu with foreground game must restore saved rect");
    }

    // 4. Closing menu while game is NOT foreground must not steal cursor confinement.
    if (state.takeRestoreRect(false, &out)) {
        return fail(5, "Must not restore ClipCursor when game window is not foreground");
    }

    // 5. Game updates ClipCursor while menu is open -> suppressed (returns false),
    //    but the updated rect is saved for restore on menu close.
    const ClipRect resizedRect{1920, 0, 3840, 1080};
    if (state.onGameClipCursor(&resizedRect, true)) {
        return fail(6, "Game ClipCursor while menu open must be suppressed");
    }
    if (!state.takeRestoreRect(true, &out) || out != resizedRect) {
        return fail(7, "Updated rect received while menu open must be restored on close");
    }

    // 6. Game explicitly releases confinement (nullptr) while menu is open ->
    //    closing menu must NOT re-confine.
    if (state.onGameClipCursor(nullptr, true)) {
        return fail(8, "ClipCursor(nullptr) while menu open still returns false");
    }
    if (state.hasGameRect() || state.takeRestoreRect(true, &out)) {
        return fail(9, "Game ClipCursor(nullptr) must clear saved rect");
    }

    // 7. Empty/inverted rect is treated as invalid and never restored.
    const ClipRect emptyRect{100, 100, 100, 200};
    if (!state.onGameClipCursor(&emptyRect, false)) {
        return fail(10, "Empty rect while menu closed still forwards to real ClipCursor");
    }
    if (state.hasGameRect() || state.takeRestoreRect(true, &out)) {
        return fail(11, "Empty rect must not be saved for restore");
    }

    // 8. reset() clears saved state (used on UiShutdown).
    state.onGameClipCursor(&clientRect, false);
    state.reset();
    if (state.hasGameRect() || state.takeRestoreRect(true, &out)) {
        return fail(12, "reset() must clear saved clip rect");
    }

    std::printf("clip_cursor_state_test PASSED\n");
    return 0;
}
