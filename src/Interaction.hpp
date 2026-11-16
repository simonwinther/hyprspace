#pragma once

#include "Geometry.hpp"

#include <chrono>
#include <optional>
#include <unordered_map>

namespace hyprspace {

    struct SWorkspaceIdentity {
        int64_t     id = 0;
        std::string name;
        bool        operator==(const SWorkspaceIdentity&) const = default;
        explicit    operator bool() const {
            return id != 0;
        }
    };

    struct SPoint {
        double x = 0, y = 0;
    };

    // Keep the hotspot inside a monitor's half-open logical bounds. The last
    // logical pixel stays inside even when native input floors coordinates.
    inline std::optional<SPoint> boundedCursor(SPoint point, const SBoxF& bounds) {
        if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(bounds.x) || !std::isfinite(bounds.y) || !std::isfinite(bounds.w) ||
            !std::isfinite(bounds.h) || bounds.w <= 0 || bounds.h <= 0 || !std::isfinite(bounds.x + bounds.w) || !std::isfinite(bounds.y + bounds.h))
            return std::nullopt;
        return SPoint{std::clamp(point.x, bounds.x, bounds.x + bounds.w - std::min(1.0, bounds.w / 2)),
                      std::clamp(point.y, bounds.y, bounds.y + bounds.h - std::min(1.0, bounds.h / 2))};
    }

    // Resize the grabbed corner while keeping the opposite corner fixed. If
    // an existing window already crosses an edge, bring its anchor back into
    // the work area. An impossible application minimum cancels the resize.
    inline std::optional<SBoxF> boundedResize(const SBoxF& initial, SPoint delta, bool left, bool top, const SBoxF& bounds, SPoint minimum = {1, 1},
                                              SPoint maximum = {INFINITY, INFINITY}, bool keepRatio = false) {
        const auto valid = [](const SBoxF& box) {
            return std::isfinite(box.x) && std::isfinite(box.y) && std::isfinite(box.w) && std::isfinite(box.h) && box.w > 0 && box.h > 0;
        };
        if (!valid(initial) || !valid(bounds) || !std::isfinite(delta.x) || !std::isfinite(delta.y) || !std::isfinite(minimum.x) || !std::isfinite(minimum.y) ||
            std::isnan(maximum.x) || std::isnan(maximum.y))
            return std::nullopt;
        minimum.x = std::max(1.0, minimum.x);
        minimum.y = std::max(1.0, minimum.y);
        if (keepRatio) {
            const auto scale = std::max(minimum.x / initial.w, minimum.y / initial.h);
            minimum          = {initial.w * scale, initial.h * scale};
        }
        if (minimum.x > bounds.w || minimum.y > bounds.h || minimum.x > maximum.x || minimum.y > maximum.y)
            return std::nullopt;

        const double x = std::clamp(initial.x + (left ? initial.w : 0), bounds.x + (left ? minimum.x : 0), bounds.x + bounds.w - (left ? 0 : minimum.x));
        const double y = std::clamp(initial.y + (top ? initial.h : 0), bounds.y + (top ? minimum.y : 0), bounds.y + bounds.h - (top ? 0 : minimum.y));
        maximum.x      = std::min(maximum.x, left ? x - bounds.x : bounds.x + bounds.w - x);
        maximum.y      = std::min(maximum.y, top ? y - bounds.y : bounds.y + bounds.h - y);
        double width   = initial.w + (left ? -delta.x : delta.x);
        double height  = initial.h + (top ? -delta.y : delta.y);
        if (keepRatio) {
            const double lo    = std::max(minimum.x / initial.w, minimum.y / initial.h);
            const double hi    = std::min(maximum.x / initial.w, maximum.y / initial.h);
            const double scale = std::clamp(std::max(width / initial.w, height / initial.h), lo, std::max(lo, hi));
            width              = initial.w * scale;
            height             = initial.h * scale;
        } else {
            width  = std::clamp(width, minimum.x, std::max(minimum.x, maximum.x));
            height = std::clamp(height, minimum.y, std::max(minimum.y, maximum.y));
        }
        return SBoxF{x - (left ? width : 0), y - (top ? height : 0), width, height};
    }

    // All input geometry is logical, including transformed portrait outputs.
    // Monitor scale is applied only when rendering. A separated fullscreen
    // preview supplies its own desktop box instead of the workspace work area.
    inline std::optional<SPoint> mapPreviewPoint(SPoint point, const SBoxF& preview, const SBoxF& desktop) {
        if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(preview.w) || !std::isfinite(preview.h) || !std::isfinite(preview.x) ||
            !std::isfinite(preview.y) || !std::isfinite(desktop.x) || !std::isfinite(desktop.y) || !std::isfinite(desktop.w) || !std::isfinite(desktop.h) ||
            preview.w <= 0 || preview.h <= 0 || desktop.w <= 0 || desktop.h <= 0)
            return std::nullopt;
        return SPoint{desktop.x + (point.x - preview.x) * desktop.w / preview.w, desktop.y + (point.y - preview.y) * desktop.h / preview.h};
    }

    // A missing hit retains the command destination but is never a valid drop.
    template <typename Target> class CTargetSelection {
      public:
        void pointer(std::optional<Target> hit, bool follow = true) {
            m_followsPointer = follow;
            refresh(std::move(hit), follow);
        }
        void refresh(std::optional<Target> hit, bool follow = true) {
            if (!follow)
                m_followsPointer = false;
            m_hit = hit;
            if (hit && m_followsPointer)
                m_selected = hit;
        }
        void keyboard(Target target) {
            m_followsPointer = false;
            m_selected       = std::move(target);
        }
        bool followsPointer() const {
            return m_followsPointer;
        }
        const std::optional<Target>& command() const {
            return m_selected;
        }
        const std::optional<Target>& drop() const {
            return m_hit;
        }
        void clear() {
            m_hit.reset();
            m_selected.reset();
            m_followsPointer = true;
        }

      private:
        std::optional<Target> m_hit, m_selected;
        bool                  m_followsPointer = true;
    };

    template <typename WeakWindow> class CVisibilityLedger {
      public:
        template <typename Read, typename Hide> void hide(WeakWindow window, Read read, Hide hideWindow) {
            auto w = window.lock();
            if (!w)
                return;
            auto saved = std::ranges::find_if(m_saved, [&](const auto& entry) { return entry.window.lock() == w; });
            if (saved == m_saved.end())
                saved = m_saved.emplace(m_saved.end(), SEntry{window, read(w), false});
            saved->hidden = true;
            hideWindow(w);
        }
        template <typename Predicate, typename Restore> void restoreIf(Predicate release, Restore restoreWindow) {
            std::erase_if(m_saved, [&](auto& entry) {
                auto w = entry.window.lock();
                if (!w)
                    return true;
                if (entry.hidden && release(w)) {
                    restoreWindow(w, entry.alpha);
                    entry.hidden = false;
                }
                return false;
            });
        }
        template <typename Restore> void restore(Restore restoreWindow) {
            restoreIf([](const auto&) { return true; }, restoreWindow);
            m_saved.clear();
        }
        size_t size() const {
            return m_saved.size();
        }

      private:
        struct SEntry {
            WeakWindow window;
            float      alpha;
            bool       hidden;
        };
        std::vector<SEntry> m_saved;
    };

    // Per-request, bounded and expiring. Capture and consumption are separate:
    // moving the pointer while a launcher processes a result cannot retarget it.
    template <typename Context> class CLaunchContexts {
      public:
        using Clock                   = std::chrono::steady_clock;
        static constexpr size_t LIMIT = 256;
        void                    prune(Clock::time_point now) {
            std::erase_if(m_contexts, [&](const auto& item) { return item.second.expires <= now; });
        }
        bool capture(std::string token, Context context, Clock::time_point now) {
            prune(now);
            if (token.empty() || m_contexts.size() >= LIMIT)
                return false;
            return m_contexts.emplace(std::move(token), SEntry{std::move(context), now + std::chrono::minutes(2), false}).second;
        }
        std::optional<Context> consume(const std::string& token, Clock::time_point now) {
            prune(now);
            const auto it = m_contexts.find(token);
            if (it == m_contexts.end() || it->second.consumed)
                return std::nullopt;
            it->second.consumed = true;
            return std::move(it->second.context);
        }
        void clear() {
            m_contexts.clear();
        }

      private:
        struct SEntry {
            Context           context;
            Clock::time_point expires;
            bool              consumed;
        };
        std::unordered_map<std::string, SEntry> m_contexts;
    };

    // The launch that may decide where a newly mapped window belongs. An
    // activation request for this very surface is its launcher's latest word.
    // A token inherited through the environment names an ancestor's launch:
    // children and later windows of a long-lived process inherit it, so it
    // counts only while that launch still awaits its first window.
    template <typename Awaiting> std::string launchOriginToken(const std::string& requested, const std::string& inherited, Awaiting&& awaiting) {
        if (!requested.empty() && awaiting(requested))
            return requested;
        return !inherited.empty() && awaiting(inherited) ? inherited : std::string{};
    }
} // namespace hyprspace
