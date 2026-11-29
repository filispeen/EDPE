#pragma once

#include <mutex>

namespace edpe {

struct ClipRect {
    long left = 0;
    long top = 0;
    long right = 0;
    long bottom = 0;

    bool isValid() const {
        return right > left && bottom > top;
    }

    bool operator==(const ClipRect& other) const = default;
};

// Tracks the game's requested ClipCursor confinement rectangle across F5 overlay open/close.
// Elite Dangerous confines the mouse on foot via user32!ClipCursor(&clientRect) while its
// DirectInput mouse stays nonexclusive/background. Releasing confinement with ClipCursor(nullptr)
// on menu open without restoring the game's latest rect on menu close leaves the cursor unconfined
// across monitors (especially under Wine/Proton X11 & Wayland pointer grabs).
class ClipCursorState {
public:
    // Records the game's latest ClipCursor request.
    // Returns true when the hook should forward lpRect to the real ClipCursor, or false when
    // the overlay menu is open and confinement must stay released (nullptr).
    bool onGameClipCursor(const ClipRect* rect, bool menuVisible) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (rect && rect->isValid()) {
            gameRect_ = *rect;
            hasGameRect_ = true;
        } else {
            hasGameRect_ = false;
        }
        return !menuVisible;
    }

    // Returns true and writes the saved confinement rect when the overlay closes while the game
    // window still owns foreground focus and had an active valid clip rect.
    bool takeRestoreRect(bool gameWindowForeground, ClipRect* outRect) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!gameWindowForeground || !hasGameRect_ || !gameRect_.isValid()) {
            return false;
        }
        if (outRect) {
            *outRect = gameRect_;
        }
        return true;
    }

    void reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        hasGameRect_ = false;
        gameRect_ = {};
    }

    bool hasGameRect() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return hasGameRect_;
    }

private:
    mutable std::mutex mutex_;
    bool hasGameRect_ = false;
    ClipRect gameRect_{};
};

} // namespace edpe
