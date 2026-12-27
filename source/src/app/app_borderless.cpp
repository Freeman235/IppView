#include "app.h"
#include "localization.h"

namespace ippview::viewer {

// The window follows the picture until the work area is full. Beyond that
// point keep the same source pixel under the pointer and pan within the frame.
bool App::fitBorderlessFrame(float requestedScale, std::optional<Point> anchor) {
    if (!borderless_ || frameLocked_ || resizingToPicture_ || IsIconic(window) || IsZoomed(window) ||
        compareActive() || inWebtoon() || (!hasImage() && !firstFramePixels_)) return false;
    RECT frame{};
    MONITORINFO monitor{sizeof(MONITORINFO)};
    if (!GetWindowRect(window, &frame) ||
        !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
    const auto& work = monitor.rcWork;
    const Point old = canvasSize();
    const Point source = firstFramePixels_ ? firstFrameImageSize_ : imageSize();
    const Point image = view_.orientedSize(source);
    if (image.x <= 0 || image.y <= 0 || old.x <= 0 || old.y <= 0) return false;
    const LONG dock = std::max(0L, frame.right - frame.left - std::lround(old.x));
    const LONG gutter = borderlessScrollEligible(image) ? dip(18) : 0;
    const LONG maxW = work.right - work.left - dock - gutter, maxH = work.bottom - work.top;
    if (maxW <= 0 || maxH <= 0) return false;
    const LONG minW = std::min<LONG>(dip(borderlessMinWidth), maxW);
    const LONG minH = std::min<LONG>(dip(borderlessMinHeight), maxH);
    const auto scale = view_.scale(old, source);
    float next = requestedScale;
    if (reading()) {
        // Do not feed a percentage of the window back into its own size.
        if (!view_.readingScale && view_.readingWidth == ReadingWidth::WindowPercent) return false;
        next = scale;
    } else {
        if (next <= 0) {
            const auto available = borderlessFit_.x > 0 && borderlessFit_.y > 0 ? borderlessFit_ : old;
            next = std::min({available.x / image.x, available.y / image.y, 1.f});
        }
        next = std::max({next, minW / image.x, minH / image.y});
    }
    const auto extent = [](float pixels, LONG minimum, LONG maximum) {
        // Keep the last pixel covered. Rounding up would blend a subpixel strip of the background.
        // A reciprocal pair of wheel deltas can land one float below an
        // integral size. Do not steadily lose a pixel on round trips.
        return static_cast<LONG>(std::clamp(std::nextafter(pixels, static_cast<float>(maximum)),
            static_cast<float>(minimum), static_cast<float>(maximum)));
    };
    const LONG w = extent(image.x * next, minW, maxW);
    const LONG h = reading() ? extent(old.y, minH, maxH) : extent(image.y * next, minH, maxH);
    const Point at = anchor.value_or(Point{old.x / 2, old.y / 2});
    const float gain = anchor ? next / scale : 1.f;
    const LONG dx = anchor ? std::lround(at.x * (1 - gain)) : std::lround((old.x - w) / 2);
    const LONG dy = anchor && !reading() ? std::lround(at.y * (1 - gain)) : std::lround((old.y - h) / 2);
    // Derive both axes from the same original image point on every animation
    // frame. Feeding rounded window positions into the next step causes drift.
    const bool animated = frameZoom_ && anchor && !reading();
    const float originX = animated ? frameZoom_->screen.x - frameZoom_->pixel.x * next : 0.f;
    const float originY = animated ? frameZoom_->screen.y - frameZoom_->pixel.y * next : 0.f;
    const auto placed = [](float origin, float extent, LONG size) {
        const auto remainder = extent - size;
        return std::lround(origin + (remainder < 1.f ? remainder * .5f : 0.f));
    };
    const LONG left = std::clamp(animated ? placed(originX, image.x * next, w) : frame.left + dx,
                                 work.left, work.right - w - dock - gutter);
    const LONG top = std::clamp(animated ? placed(originY, image.y * next, h) : frame.top + dy,
                                work.top, work.bottom - h);
    if (!reading()) {
        if (animated) {
            view_.pan = {originX - left + (image.x * next - w) / 2,
                         originY - top + (image.y * next - h) / 2};
        } else if (anchor) {
            const auto before = view_.bounds(old, source);
            view_.pan = {frame.left - left + at.x - (at.x - before.left) * gain + (image.x * next - w) / 2,
                         frame.top - top + at.y - (at.y - before.top) * gain + (image.y * next - h) / 2};
        } else if (requestedScale <= 0) {
            view_.pan = {0, std::max(0.f, (image.y * next - h) / 2)};
        }
        if (image.x * next - w < 1.f) view_.pan.x = 0;
        if (image.y * next - h < 1.f) view_.pan.y = 0;
        if (view_.mode != ZoomMode::Actual || next != 1.f) {
            if (view_.mode != ZoomMode::Width || std::abs(w / image.x - next) > .00001f)
                view_.mode = ZoomMode::Manual;
            view_.manualScale = next;
        }
    }
    view_.clamp({static_cast<float>(w), static_cast<float>(h)}, source);
    if (left == frame.left && top == frame.top && w + dock == frame.right - frame.left &&
        h == frame.bottom - frame.top) return false;
    resizingToPicture_ = true;
    if (windowDragOffset_) {
        windowDragOffset_->x += frame.left - left;
        windowDragOffset_->y += frame.top - top;
    }
    // The hidden render child defines the viewport. Publish origin, extent and pixels in a single
    // UpdateLayeredWindow so that the desktop never sees a resized, unpainted layered window.
    const bool published = anchor && !dock && renderer_->transparent() && !loading_ && presentedMs_ > 0 &&
        !firstFramePixels_ && SetWindowPos(canvas, nullptr, 0, 0, w, h,
            SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOREDRAW) && drawCanvas(POINT{left, top});
    if (published) {
        // A layered update may move the HWND without delivering WM_WINDOWPOSCHANGED.
        updateBorderlessTitle();
        layoutReadingHint();
    } else {
        SetWindowPos(window, nullptr, left, top, w + dock, h, SWP_NOACTIVATE | SWP_NOZORDER);
    }
    resizingToPicture_ = false;
    return published;
}

// Keep the opposite edge fixed while resizing a picture. A very tall image
// may already be clipped by the work area, in which case preserve that viewport.
bool App::sizeBorderlessFrame(WPARAM edge, RECT& frame) const {
    if (!borderless_ || frameLocked_ || !hasImage() || reading() || compareActive() || ocrDockWidth_) return false;
    const auto original = resizeZoomStart_ ? resizeZoomStart_->first : canvasSize();
    if (original.x < 1 || original.y < 1) return false;
    const auto horizontal = (frame.right - frame.left) / original.x;
    const auto vertical = (frame.bottom - frame.top) / original.y;
    const bool fromSide = edge == WMSZ_LEFT || edge == WMSZ_RIGHT;
    const bool fromEnd = edge == WMSZ_TOP || edge == WMSZ_BOTTOM;
    const bool useWidth = fromSide || (!fromEnd && std::abs(horizontal - 1) >= std::abs(vertical - 1));
    float gain = std::max({useWidth ? horizontal : vertical, dip(borderlessMinWidth) / original.x,
                           dip(borderlessMinHeight) / original.y});
    MONITORINFO monitor{sizeof(MONITORINFO)};
    if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
        const auto& work = monitor.rcWork;
        gain = std::min({gain, (work.right - work.left) / original.x, (work.bottom - work.top) / original.y});
    }
    const LONG width = std::lround(original.x * gain), height = std::lround(original.y * gain);
    if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) frame.left = frame.right - width;
    else frame.right = frame.left + width;
    if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) frame.top = frame.bottom - height;
    else frame.bottom = frame.top + height;
    return true;
}

// Both hit testing and placement use the on-screen portion of the image,
// including letterboxing in a locked frame and clipping when zoomed in.
Rect App::borderlessPicture() const {
    const auto size = canvasSize();
    Rect bounds{0, 0, size.x, size.y};
    if (inWebtoon() && webtoon_->ready()) {
        if (const auto page = webtoon_->visionPage()) {
            bounds.left = std::clamp(page->destination.left, 0.f, size.x);
            bounds.right = std::clamp(page->destination.right, bounds.left, size.x);
        }
    } else if (hasImage() && !compareActive()) {
        const auto image = pixelBounds(displayView().bounds(size, imageSize()));
        bounds = {std::clamp(image.left, 0.f, size.x), std::clamp(image.top, 0.f, size.y),
                  std::clamp(image.right, 0.f, size.x), std::clamp(image.bottom, 0.f, size.y)};
    }
    return bounds;
}

void App::updateBorderlessScroll() {
    if (!borderlessScroll_) return;
    const bool visible = IsWindowVisible(borderlessScroll_) != FALSE;
    const auto bar = borderless_ && !IsIconic(window) && IsWindowVisible(window) ? readingScrollbar() : std::nullopt;
    if (!bar) {
        if (visible) ShowWindow(borderlessScroll_, SW_HIDE);
        scrollHover_ = false;
        return;
    }
    const auto& track = bar->track;
    POINT pos{std::lround(track.left), std::lround(track.top)};
    ClientToScreen(canvasWindow(), &pos);
    RECT target{pos.x, pos.y, pos.x + std::lround(track.width()), pos.y + std::lround(track.height())};
    RECT current{};
    GetWindowRect(borderlessScroll_, &current);
    const auto& thumb = bar->thumb;
    const RECT next{std::lround(thumb.left - track.left), std::lround(thumb.top - track.top),
                    std::lround(thumb.right - track.left), std::lround(thumb.bottom - track.top)};
    const bool changed = !visible || !EqualRect(&scrollThumb_, &next);
    scrollThumb_ = next;
    if (!visible || !EqualRect(&current, &target))
        SetWindowPos(borderlessScroll_, HWND_TOP, pos.x, pos.y, target.right - pos.x, target.bottom - pos.y,
                     SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (changed) InvalidateRect(borderlessScroll_, nullptr, FALSE);
}

void App::hoverBorderless(Point point) {
    if (!borderless_ || dragging_ || windowDragOffset_ || readingGrab_ || seeking_ || movingOverview_) return;
    const auto picture = borderlessPicture();
    const int band = dip(borderlessTitleHoverDip);
    if (point.x < picture.left || point.x >= picture.right) return;
    const int above = prefs_.borderlessTitle == BorderlessTitleMode::Above ? dip(borderlessTitleHeightDip) : band;
    if (point.y >= picture.top - above && point.y < picture.top + band) revealBorderlessTitle();
    else if (std::abs(point.y - picture.bottom) <= band) revealBorderlessTitle(true);
}

void App::toggleFrameLock() {
    frameLocked_ = !frameLocked_;
    auto button = GetDlgItem(bottomGrip_, frameLockButton);
    SetWindowTextW(button, tr(frameLocked_ ? L"解锁" : L"锁定"));
    invalidateBorderlessTitle();
    SetFocus(canvasWindow());
    if (!frameLocked_ && hasImage()) {
        fitBorderlessFrame(view_.scale(canvasSize(), imageSize()));
        refresh();
    }
    revealBorderlessTitle(true);
}

} // namespace ippview::viewer
