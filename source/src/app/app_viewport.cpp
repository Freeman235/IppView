#include "app.h"
#include "windows_compat.h"
#include <commctrl.h>
#include <windowsx.h>
#include <imm.h>

namespace ippview::viewer {

namespace {
constexpr int zoomInputId = 2090;

int zoomSliderPosition(float scale) {
    const float logRange = std::log(View::maxManualScale / View::minManualScale);
    const float clamped = std::clamp(scale, View::minManualScale, View::maxManualScale);
    return static_cast<int>(std::lround(zoomSliderMax * std::log(clamped / View::minManualScale) / logRange));
}

float zoomSliderScale(int position) {
    if (position == zoomSliderPosition(1)) return 1;
    return View::minManualScale * std::pow(View::maxManualScale / View::minManualScale,
                                         static_cast<float>(position) / zoomSliderMax);
}

unsigned borderlessFrameLimit(bool layered, Point viewport) {
    // UpdateLayeredWindow transfers the entire surface even when the visible
    // source changes by one pixel. Coalesce large readbacks at 60 Hz.
    return layered && viewport.x * viewport.y >= 1024 * 1024 ? 60 : 120;
}

Clock::duration refreshInterval(HWND window, unsigned limit = 0) {
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    const bool known = GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) &&
        EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1;
    unsigned hz = known ? mode.dmDisplayFrequency : 60;
    if (limit) hz = std::min(hz, limit);
    return std::chrono::duration_cast<Clock::duration>(std::chrono::seconds(1)) / hz;
}
} // namespace

void App::advanceWheelZoom(Clock::time_point now) {
    using namespace std::chrono;
    auto& motion = *wheelZoom_;
    const auto elapsed = now - motion.start;
    if (elapsed >= motion.duration) {
        wheelZoom_.reset();
        if (dragging_ || liveResize_) return;
        if (viewInMotion()) finishViewMotion();
        else scheduleDetail(); // Small images and animations skip the motion timer.
        return;
    }
    // Keep the speed steady through closely spaced ticks. Brake to a stop
    // over the last third only if no new destination arrives.
    const float phase = duration<float>(elapsed).count() / duration<float>(motion.duration).count();
    const float t = phase < 2.f / 3 ? 1.2f * phase : 1.f - 1.8f * (1.f - phase) * (1.f - phase);
    // The same fraction for scale and pan keeps the cursor's image point
    // stationary. bounds() applies the usual constraints at the canvas edges.
    auto& frame = motion.frame;
    frame.manualScale = std::lerp(motion.from.manualScale, view_.manualScale, t);
    frame.pan.x = std::lerp(motion.from.pan.x, view_.pan.x, t);
    frame.pan.y = std::lerp(motion.from.pan.y, view_.pan.y, t);
    motion.sampled = now;
    if (now >= motion.next) motion.next = std::min(motion.start + motion.duration, now + motion.interval);
}

void App::advanceFrameZoom(Clock::time_point now) {
    if (!borderless_ || frameLocked_ || loading_ || !hasImage() || reading() || liveResize_ ||
        IsZoomed(window) || IsIconic(window) || windowDragOffset_) {
        frameZoom_.reset();
        return;
    }
    using namespace std::chrono;
    const auto motion = *frameZoom_;
    constexpr auto duration = milliseconds(60);
    const bool final = now - motion.start >= duration;
    const float t = final ? 1.f : std::chrono::duration<float>(now - motion.start).count() / .060f;
    const float scale = std::lerp(motion.from, motion.target, t * (2.f - t));
    frameZoom_->next = std::min(motion.start + duration, now + motion.interval);
    POINT at{std::lround(motion.screen.x), std::lround(motion.screen.y)};
    ScreenToClient(canvas, &at);
    const bool published = fitBorderlessFrame(scale, Point{static_cast<float>(at.x), static_cast<float>(at.y)});
    if (final) {
        frameZoom_.reset();
        finishViewMotion();
        syncNavigator();
    } else if (!published) {
        invalidateCanvas();
        UpdateWindow(canvasWindow());
    }
    if (published && !final) ValidateRect(window, nullptr);
}

void App::zoom(float multiplier, Point point, int wheelDelta) {
    const bool wheelInput = wheelDelta != 0;
    resizeZoomStart_.reset();
    if (!hasImage() && !firstFramePixels_) return;
    if (readingLocked_) { invalidateBar(); return; }
    if (compareActive()) { compareZoom(multiplier, point, wheelInput); return; }
    scheduleProgress();
    if (inWebtoon()) {
        if (!webtoon_->ready()) return;
        const float width = webtoon_->layoutWidth();
        webtoonWidth_ = std::clamp(width * multiplier, std::min(width, 64.0f),
                                   std::max(width, static_cast<float>(maxReadingPixels)));
        stopReadingScroll();
        refresh();
        return;
    }
    if (loading_ && !reading()) readingCheckPending_ = carryReading_ = false;
    stopReadingScroll();
    const auto now = Clock::now();
    const bool rapid = now - std::exchange(lastZoom_, now) < std::chrono::milliseconds(80);
    if (!reading()) beforeWidth_.reset();
    else {
        const auto size = canvasSize();
        if (!view_.bounds(size, imageSize()).contains(point)) point = {size.x / 2, size.y / 2};
    }
    const auto viewport = canvasSize();
    const auto source = firstFramePixels_ ? firstFrameImageSize_ : imageSize();
    const bool follow = borderless_ && !frameLocked_ && !IsZoomed(window);
    bool published = false;
    View from = displayView();
    const bool animate = !borderless_ && wheelInput && !reading() && !loading_ && !firstFramePixels_ && !liveResize_ &&
        !dragging_ && !movingOverview_ && !IsIconic(window);
    beginViewMotion();
    if (follow && !reading()) {
        const float old = view_.scale(viewport, source);
        const bool smooth = wheelInput && !loading_ && !firstFramePixels_ && !liveResize_ &&
            !dragging_ && !windowDragOffset_ && !movingOverview_ && !ocrDockWidth_ && image_.animationFrames < 2 &&
            viewInMotion() && !IsIconic(window);
        const float base = smooth && frameZoom_ ? frameZoom_->target : old;
        const auto extent = view_.orientedSize(source);
        const float minimum = std::min(old, std::max({View::minManualScale, dip(borderlessMinWidth) / extent.x,
                                                       dip(borderlessMinHeight) / extent.y}));
        const float next = std::clamp(base * multiplier, minimum, std::max(old, View::maxManualScale));
        if (smooth) {
            const auto bounds = view_.bounds(viewport, source);
            POINT screen{std::lround(point.x), std::lround(point.y)};
            ClientToScreen(canvas, &screen);
            const Point location{static_cast<float>(screen.x), static_cast<float>(screen.y)};
            Point pixel{(point.x - bounds.left) / old, (point.y - bounds.top) / old};
            if (frameZoom_ && frameZoom_->screen.x == location.x && frameZoom_->screen.y == location.y)
                pixel = frameZoom_->pixel;
            const auto interval = frameZoom_ ? frameZoom_->interval :
                refreshInterval(window, borderlessFrameLimit(renderer_->transparent(), viewport));
            const auto due = frameZoom_ ? std::max(now, frameZoom_->next) : now;
            ensureFrameTimer();
            cancelDetailRequest();
            // Retarget from the visible frame. Preserve the exact destination for
            // subsequent notches even when the compositor has skipped a frame.
            frameZoom_ = FrameZoom{old, next, location, pixel, now - std::chrono::milliseconds(5), due, interval};
            if (InSendMessage()) PostMessageW(window, WM_NULL, 0, 0);
            return;
        }
        frameZoom_.reset();
        view_.mode = ZoomMode::Manual;
        view_.manualScale = old;
        published = fitBorderlessFrame(next, point);
    } else {
        view_.zoom(viewport, source, point, multiplier);
        if (follow) fitBorderlessFrame();
    }
    if (reading()) layoutReadingHint();
    if (animate) {
        from.manualScale = from.scale(viewport, source);
        from.clamp(viewport, source);
        if (from.manualScale != view_.manualScale) {
            const bool zoomIn = multiplier > 1;
            const bool continuing = wheelZoom_ && wheelZoom_->zoomIn == zoomIn;
            const auto interval = wheelZoom_ ? wheelZoom_->interval : refreshInterval(window);
            // Give the first tick and reversals a visible response on input.
            // Sub-frame deltas share a deadline and consume elapsed time only once.
            const auto lead = continuing ? std::min(now - wheelZoom_->sampled, interval) : std::chrono::milliseconds(8);
            const auto next = continuing ? wheelZoom_->next : now;
            // A coalesced multi-notch message already represents a burst.
            // Leave time for the final full-resolution crop after a large jump.
            const UINT durationMs = std::abs(wheelDelta) > WHEEL_DELTA ? 88 :
                continuing ? (rapid ? 100 : 140) : 120;
            ensureFrameTimer();
            if (!wheelZoom_) SetTimer(window, wheelFallbackTimer, 16, nullptr);
            refresh(std::nullopt, from.mode != ZoomMode::Manual);
            wheelZoom_ = WheelZoom{from, view_, now - lead, now, next,
                                   std::chrono::milliseconds(durationMs), interval, zoomIn};
            wheelFramePending_ = true;
            advanceWheelZoom(now);
            if (!continuing) {
                UpdateWindow(canvasWindow());
                if (InSendMessage()) PostMessageW(window, WM_NULL, 0, 0);
            }
            return;
        }
    }
    const bool resampling = image_.regionDecoder == RegionDecoder::IppStill &&
        view_.mode == ZoomMode::Manual && view_.manualScale < 1;
    const bool jpeg = image_.regionDecoder == RegionDecoder::Jpeg;
    const UINT delay = rapid ? (expensivePngDetail() ? 50 : (resampling || jpeg) ? 20 : 0) : 0;
    refresh(delay);
    if (published) ValidateRect(window, nullptr);
    else if (follow && !loading_ && !firstFramePixels_) UpdateWindow(canvasWindow());
}

void App::setMode(ZoomMode mode) {
    if ((!hasImage() && !firstFramePixels_) || readingLocked_) return;
    if (compareActive()) { compareMode(mode); return; }
    if (inWebtoon()) {
        setReadingWidth(mode == ZoomMode::Actual ? ReadingWidth::Actual : ReadingWidth::Fit);
        return;
    }
    if (reading()) endReading();
    if (loading_) readingCheckPending_ = carryReading_ = false;
    resizeZoomStart_.reset();
    if (mode == ZoomMode::Actual) detailBlendStart_ = {};
    if (mode == ZoomMode::Width && beforeWidth_) {
        view_ = *beforeWidth_;
        beforeWidth_.reset();
    } else {
        if (mode == ZoomMode::Width) beforeWidth_ = view_;
        else beforeWidth_.reset();
        view_.setMode(mode, canvasSize(), firstFramePixels_ ? firstFrameImageSize_ : imageSize());
    }
    if (borderless_)
        fitBorderlessFrame(mode == ZoomMode::Fit ? 0.f :
            view_.scale(canvasSize(), firstFramePixels_ ? firstFrameImageSize_ : imageSize()));
    refresh();
}

Point App::wheelPoint(LPARAM coordinates) const {
    POINT point{GET_X_LPARAM(coordinates), GET_Y_LPARAM(coordinates)};
    ScreenToClient(canvas, &point);
    return {static_cast<float>(point.x), static_cast<float>(point.y)};
}

void App::wheel(int delta, bool ctrl, Point point) {
    if (visionCropStart_) return;
    hideReadingTooltip(true);
    if (!ctrl && thumbnailStrip_ && thumbnailStrip_->visible()) {
        POINT screen{static_cast<LONG>(point.x), static_cast<LONG>(point.y)};
        ClientToScreen(canvas, &screen);
        if (thumbnailStrip_->wheelAt(screen, delta)) return;
    }
    if (borderless_ && !reading() && !ctrl) {
        if (const auto bar = readingScrollbar(); bar && bar->track.contains(point)) {
            setReadingOffset(readingOffset() - static_cast<double>(dip(96)) * delta / WHEEL_DELTA);
            viewportChanged();
            return;
        }
    }
    if (!ctrl && reading() && (hasImage() || firstFramePixels_)) {
        const double speed = prefs_.customReadingWheel ? prefs_.readingWheelPercent / 100.0 : 1.0;
        scrollReading(-static_cast<double>(dip(96)) * speed * delta / WHEEL_DELTA, true);
    } else if (!ctrl && !compareActive() && view_.mode == ZoomMode::Width && hasImage()) {
        view_.pan.y += static_cast<float>(dip(96)) * delta / WHEEL_DELTA;
        view_.clamp(canvasSize(), imageSize());
        refresh();
    } else if (!ctrl && prefs_.wheelPages) {
        wheelRemainder_ += delta;
        const int ticks = wheelRemainder_ / WHEEL_DELTA;
        wheelRemainder_ %= WHEEL_DELTA;
        if (ticks) {
            const auto steps = std::exchange(pendingBrowseSteps_, 0) - ticks;
            if (steps) navigate(steps);
            else cancelQueuedBrowse();
        }
    } else {
        zoom(std::pow(1.0f + prefs_.wheelZoomPercent / 100.0f, static_cast<float>(delta) / WHEEL_DELTA), point, delta);
    }
}

std::optional<Overview> App::overview() const {
    const bool provisional = loading_ && holdBrowseFrame_ && firstFramePixels_;
    if (externalOverview_ || (!hasImage() && !provisional) || !wantsNavigator()) return {};
    const Point size = canvasSize();
    const auto source = provisional ? firstFrameImageSize_ : imageSize();
    if (prefs_.navigator == NavigatorMode::Auto && !view_.clipped(size, source)) return {};
    if (size.x < dip(300) || size.y < dip(160)) return {};
    const float width = std::min(size.x / 3, static_cast<float>(dip(ui::navigatorWidth)));
    const float height = std::min(size.y * 0.45f, static_cast<float>(dip(ui::navigatorHeight)));
    const float roomX = size.x - width, roomY = size.y - height;
    const auto saved = prefs_.navigatorCanvas;
    const float left = saved ? roomX * saved->x / 10000.0f : std::max(0.0f, roomX - dip(16));
    const auto defaultTop = !slideshow_ || reading() ? readingControlsTop() + dip(44) : dip(12);
    const float top = saved ? roomY * saved->y / 10000.0f : std::min(roomY, static_cast<float>(defaultTop));
    return makeOverview({left, top, left + width, top + height}, displayView().bounds(size, source), size,
                        static_cast<float>(dip(8)), static_cast<float>(dip(22)));
}

bool App::wantsNavigator() const {
    return !compareActive() && !inWebtoon() && (!reading() || !prefs_.readingScrollbar || prefs_.navigator == NavigatorMode::Detached ||
            prefs_.navigator == NavigatorMode::Left || prefs_.navigator == NavigatorMode::Right) &&
           prefs_.navigator != NavigatorMode::Off && !fullscreen_ && !borderless_ && !IsIconic(window);
}

void App::syncNavigator() {
    if (!navigator_) return;
    const auto mode = prefs_.navigator;
    const bool detached = mode == NavigatorMode::Detached;
    const bool external = detached || mode == NavigatorMode::Right || mode == NavigatorMode::Left;
    const bool eligible = external && IsWindowVisible(window) && wantsNavigator();
    // Switching files may move the old thumbnail into the texture cache. The
    // layered window already owns its pixels, just as the canvas owns its last frame.
    if (eligible && externalOverview_ && loading_ && holdBrowseFrame_) return;
    const bool previous = std::exchange(externalOverview_, false);
    if (eligible && hasImage()) {
        const int width = dip(196), height = dip(160);
        if (const auto placement = navigatorPlacement(window, mode, prefs_.navigatorDesktop, prefs_.navigatorDockY,
                                                      width, height, dip(detached ? 8 : 2))) {
            const auto size = canvasSize();
            const auto geometry = makeOverview({0, 0, static_cast<float>(width), static_cast<float>(height)},
                view_.bounds(size, imageSize()), size, static_cast<float>(dip(8)), static_cast<float>(dip(22)));
            externalOverview_ = navigator_->show(*placement, geometry, colors_.overview, view_);
        }
    }
    if (!externalOverview_ && (previous || external)) navigator_->hide();
    if (previous != externalOverview_) invalidateCanvas();
    const auto nav = overview();
    if ((nav ? std::optional{nav->panel} : std::nullopt) != readingNavigatorBounds_) layoutReadingHint();
}

void App::moveOverview(Point point) {
    const auto nav = overview();
    if (!nav) return;
    const auto size = canvasSize();
    const auto position = [](float wanted, float room) {
        return room <= 0 ? 0 : static_cast<int>(std::lround(std::clamp(wanted / room, 0.0f, 1.0f) * 10000));
    };
    const NavigatorPosition next{position(point.x - overviewGrab_.x, size.x - nav->panel.width()),
                                 position(point.y - overviewGrab_.y, size.y - nav->panel.height())};
    if (prefs_.navigatorCanvas == next) return;
    prefs_.navigatorCanvas = next;
    overviewMoved_ = true;
    layoutReadingHint();
    invalidateCanvas();
}

ImageRegion App::visibleSource(Point viewport) const {
    return sourceRegion({0, 0, viewport.x, viewport.y}, viewport);
}

ImageRegion App::sourceRegion(Rect box, Point viewport, const WebtoonVisionPage* chapter) const {
    auto size = imageSize();
    if (viewport.x <= 0 || viewport.y <= 0) return {};
    Rect local;
    if (chapter) {
        size = {static_cast<float>(chapter->source.width), static_cast<float>(chapter->source.height)};
        const auto& frame = chapter->destination;
        const auto x = [&](float value) { return (value - frame.left) * size.x / frame.width(); };
        const auto y = [&](float value) { return (value - frame.top) * size.y / frame.height(); };
        local = {x(box.left), y(box.top), x(box.right), y(box.bottom)};
    } else {
        const auto oriented = view_.orientedSize(size);
        const auto scale = view_.scale(viewport, size);
        if (scale <= 0) return {};
        const auto frame = view_.bounds(viewport, size);
        const auto x = [&](float value) { return std::clamp((value - frame.left) / scale, 0.0f, oriented.x); };
        const auto y = [&](float value) { return std::clamp((value - frame.top) / scale, 0.0f, oriented.y); };
        local = orientRect(view_.mirror({x(box.left), y(box.top), x(box.right), y(box.bottom)}, oriented),
                           oriented, -view_.turns);
    }
    const auto x = static_cast<unsigned>(std::floor(std::clamp(local.left, 0.0f, size.x)));
    const auto y = static_cast<unsigned>(std::floor(std::clamp(local.top, 0.0f, size.y)));
    const auto right = static_cast<unsigned>(std::ceil(std::clamp(local.right, 0.0f, size.x)));
    const auto bottom = static_cast<unsigned>(std::ceil(std::clamp(local.bottom, 0.0f, size.y)));
    return {x, y, right - x, bottom - y};
}

void App::invalidateBar() {
    if (!bar_) return;
    InvalidateRect(bar_, nullptr, FALSE);
    if (!zoomSlider_ || !prefs_.showZoomSlider) return;
    const bool enabled = hasImage();
    if (!enabled) {
        if (GetCapture() == zoomSlider_) ReleaseCapture();
        if (GetFocus() == zoomSlider_) SetFocus(canvasWindow());
    }
    if (enabled != (IsWindowEnabled(zoomSlider_) != FALSE)) EnableWindow(zoomSlider_, enabled);
    const int position = zoomSliderPosition(enabled ? currentZoom() : 1);
    if (SendMessageW(zoomSlider_, TBM_GETPOS, 0, 0) != position)
        SendMessageW(zoomSlider_, TBM_SETPOS, FALSE, position);
    InvalidateRect(zoomSlider_, nullptr, FALSE);
}

float App::currentZoom() const {
    if (compareActive()) {
        const auto pane = compareViewport(canvasSize(), compare_.split);
        return compare_.activeA() ? compare_.reference.scale(pane, compare_.source) : view_.scale(pane, imageSize());
    }
    if (inWebtoon()) return std::max(1.0f, webtoon_->width()) / activeWebtoonPageWidth();
    return view_.scale(canvasSize(), firstFramePixels_ ? firstFrameImageSize_ : imageSize());
}

void App::setSliderZoom(int position) {
    if (!prefs_.showZoomSlider || !hasImage()) return;
    const float scale = currentZoom();
    if (zoomSliderPosition(scale) == position) return;
    const auto size = canvasSize();
    zoom(zoomSliderScale(position) / scale, {size.x / 2, size.y / 2});
}

RECT App::zoomTrack() const {
    RECT client{};
    GetClientRect(zoomSlider_, &client);
    return zoomTrack(client);
}

RECT App::zoomTrack(RECT client) const {
    const LONG margin = std::min<LONG>(dip(7), std::max(0L, (client.right - client.left - 2) / 2));
    const LONG left = client.left + margin;
    return {left, client.top, std::max(left + 1, client.right - margin - 1), client.bottom};
}

void App::showOverlayToolbar() {
    if (!bar_ || !overlayToolbar() || borderless_ || IsIconic(window)) return;
    if (!toolbarVisible_ || toolbarHiding_) startToolbarFade(false);
    SetTimer(window, toolbarTimer, ui::overlayIdle, nullptr);
}

void App::hideOverlayToolbar() {
    if (!bar_) return;
    KillTimer(window, toolbarTimer);
    setToolHover(nullptr);
    if (overlayToolbar() && toolbarVisible_ && !toolbarHiding_) startToolbarFade(true);
    else if (!overlayToolbar()) {
        KillTimer(window, toolbarFadeTimer);
        toolbarVisible_ = toolbarHiding_ = false;
    }
}

void App::startToolbarFade(bool hide) {
    toolbarHiding_ = hide;
    toolbarFadeAt_ = GetTickCount64();
    BOOL animations = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0);
    const bool animate = !highContrast_ && animations &&
        (GetWindowLongPtrW(bar_, GWL_EXSTYLE) & WS_EX_LAYERED) != 0;
    if (!hide) toolbarVisible_ = true;
    if (!animate || !SetTimer(window, toolbarFadeTimer, 15, nullptr))
        toolbarFadeAt_ -= ui::overlayDuration;
    tickToolbarFade();
}

void App::tickToolbarFade() {
    if (!overlayToolbar() || borderless_) {
        KillTimer(window, toolbarFadeTimer);
        toolbarVisible_ = toolbarHiding_ = false;
        SetWindowPos(bar_, nullptr, 0, toolbarTop_, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER |
            (borderless_ ? SWP_HIDEWINDOW : SWP_SHOWWINDOW));
        return;
    }
    const float t = std::min(1.f, static_cast<float>(GetTickCount64() - toolbarFadeAt_) / ui::overlayDuration);
    const float opacity = toolbarHiding_ ? 1 - t * (2 - t) : t * (2 - t);
    toolbarAlpha_ = static_cast<BYTE>(std::lround(ui::overlayOpacity * opacity));
    if (GetWindowLongPtrW(bar_, GWL_EXSTYLE) & WS_EX_LAYERED)
        SetLayeredWindowAttributes(bar_, 0, toolbarAlpha_, LWA_ALPHA);
    const bool hidden = toolbarHiding_ && t == 1;
    SetWindowPos(bar_, HWND_TOP, 0, toolbarTop_ + static_cast<int>(std::lround(dip(ui::overlayShift) * (1 - opacity))),
                 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | (hidden ? SWP_HIDEWINDOW : SWP_SHOWWINDOW));
    if (t == 1) {
        KillTimer(window, toolbarFadeTimer);
        toolbarVisible_ = !hidden;
        toolbarHiding_ = false;
    }
}

void App::seek(Point point) {
    const auto nav = overview();
    if (nav) seekTarget(overviewTarget(*nav, point));
}

void App::seekTarget(Point target) {
    if (!hasImage()) return;
    wheelZoom_.reset();
    const Point size = canvasSize();
    const Rect picture = view_.bounds(size, imageSize());
    if (!readingLocked_) view_.pan.x = (0.5f - target.x) * picture.width();
    if (!reading()) view_.pan.y = (0.5f - target.y) * picture.height();
    if (reading()) {
        stopReadingScroll();
        view_.scrollReading(size, imageSize(), target.y * picture.height() - size.y / 2);
        scheduleProgress();
    }
    view_.clamp(size, imageSize());
    if (dragging_) beginViewMotion();
    viewportChanged();
}

void App::mouseDown(Point point) {
    if (wheelZoom_ || frameZoom_) {
        wheelZoom_.reset();
        frameZoom_.reset();
        invalidateCanvas();
    }
    hideReadingTooltip(true);
    SetFocus(canvasWindow());
    stopReadingScroll();
    if (!hasImage()) return;
    if (borderless_ && !reading() && !compareActive() && !view_.clipped(canvasSize(), imageSize())) {
        POINT screen{std::lround(point.x), std::lround(point.y)};
        ClientToScreen(canvasWindow(), &screen);
        startWindowDrag(screen);
        return;
    }
    if (compareActive() && compare_.split) {
        const bool left = point.x < compareViewport(canvasSize(), true).x;
        if (std::exchange(compare_.leftActive, left) != left) syncButtons();
    }
    const auto nav = overview();
    if (nav && nav->handle.contains(point)) {
        movingOverview_ = true;
        overviewGrab_ = {point.x - nav->panel.left, point.y - nav->panel.top};
        SetCapture(canvasWindow());
        updateEdgeTargets();
        return;
    }
    seeking_ = nav && nav->thumbnail.contains(point);
    if (nav && nav->panel.contains(point) && !seeking_) return;
    dragging_ = true;
    dragLast_ = point;
    SetCapture(canvasWindow());
    updateEdgeTargets();
    if (seeking_) seek(point);
}

void App::presentPanFrame(Clock::time_point now) {
    panPending_ = false;
    nextPanFrame_ = now + panInterval_;
    scheduleDetail();
    // The embedded overview moves with the canvas. Only a separate window needs syncing.
    if (externalOverview_ || prefs_.navigator == NavigatorMode::Auto) syncNavigator();
    invalidateCanvas();
}

void App::panChanged() {
    const bool firstPan = !panHeld();
    beginViewMotion();
    if (!panHeld() || liveResize_) {
        viewportChanged();
        return;
    }
    // Clamp every input delta, but plan crops and redraw only once per display interval.
    if (firstPan || panInterval_ == Clock::duration::zero()) {
        ensureFrameTimer();
        panInterval_ = refreshInterval(window, borderless_ ? borderlessFrameLimit(renderer_->transparent(), canvasSize()) : 0);
    }
    const auto now = Clock::now();
    if (firstPan || now >= nextPanFrame_) {
        presentPanFrame(now);
        if (firstPan && !borderless_) UpdateWindow(canvasWindow());
    } else if (!std::exchange(panPending_, true) && InSendMessage()) {
        PostMessageW(window, WM_NULL, 0, 0); // Wake GetMessage for synchronous input.
    }
}

void App::mouseMove(Point point) {
    if (movingOverview_) { moveOverview(point); return; }
    if (!dragging_) return;
    if (compareActive()) {
        const Point delta{point.x - dragLast_.x, point.y - dragLast_.y};
        dragLast_ = point;
        if (delta.x || delta.y) comparePan(delta);
        return;
    }
    if (seeking_) seek(point);
    else if (inWebtoon()) {
        if (!readingLocked_) webtoon_->pan(point.x - dragLast_.x);
        setReadingOffset(readingOffset() - (point.y - dragLast_.y) * (prefs_.readingDragPercent / 100.f));
        dragLast_ = point;
        invalidateCanvas();
    } else {
        const auto previousPan = view_.pan;
        const auto viewport = canvasSize(), image = imageSize();
        const double previousOffset = reading() ? view_.readingOffset(viewport, image) : 0;
        const float speed = (reading() ? prefs_.readingDragPercent : prefs_.dragPercent) / 100.f;
        const float dy = (point.y - dragLast_.y) * speed;
        if (!readingLocked_) view_.pan.x += (point.x - dragLast_.x) * (reading() ? 1.f : speed);
        if (reading()) view_.scrollReading(viewport, image, previousOffset - dy);
        else view_.pan.y += dy;
        view_.clamp(viewport, image);
        dragLast_ = point;
        if (view_.pan.x == previousPan.x && view_.pan.y == previousPan.y &&
            (!reading() || view_.readingOffset(viewport, image) == previousOffset)) return;
        if (reading()) scheduleProgress();
        panChanged();
    }
}

void App::mouseUp() {
    const bool save = movingOverview_ && overviewMoved_;
    movingOverview_ = overviewMoved_ = false;
    const bool wasDragging = dragging_;
    dragging_ = seeking_ = false;
    if (GetCapture() == canvasWindow()) ReleaseCapture();
    updateEdgeTargets();
    if (wasDragging) {
        if (panPending_) syncNavigator();
        if (viewInMotion()) finishViewMotion();
        else if (reading()) scheduleDetail();
        if (readingActivePanel_) updateReadingUi();
    }
    if (save) applySettings();
}

void App::beginZoomInput() {
    if (!hasImage() || readingLocked_ || loading_ || IsRectEmpty(&zoomLabel_)) return;
    if (!zoomInput_) {
        zoomInput_ = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_TABSTOP | ES_RIGHT | ES_AUTOHSCROLL, 0, 0, 0, 0, bar_,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(zoomInputId)), GetModuleHandleW(nullptr), nullptr);
        if (!zoomInput_) return;
        if (!SetWindowSubclass(zoomInput_, zoomInputProc, 1, reinterpret_cast<DWORD_PTR>(this))) {
            DestroyWindow(std::exchange(zoomInput_, nullptr));
            return;
        }
        SendMessageW(zoomInput_, EM_SETLIMITTEXT, 12, 0);
    }
    wchar_t text[32]{};
    swprintf_s(text, L"%.1f", currentZoom() * 100);
    SetWindowTextW(zoomInput_, text);
    SendMessageW(zoomInput_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
    const int height = ui::evenPixels(ui::button, windowDpi(window));
    SetWindowPos(zoomInput_, HWND_TOP, zoomLabel_.left, (zoomLabel_.bottom - height) / 2,
                 zoomLabel_.right - zoomLabel_.left, height, SWP_SHOWWINDOW);
    SetFocus(zoomInput_);
    SendMessageW(zoomInput_, EM_SETSEL, 0, -1);
    invalidateBar();
}

void App::closeZoomInput(bool apply, bool refocus) {
    if (!zoomInput_ || !IsWindowVisible(zoomInput_)) return;
    float amount{};
    if (apply) {
        wchar_t text[32]{};
        wchar_t* end{};
        const int length = GetWindowTextW(zoomInput_, text, static_cast<int>(std::size(text)));
        amount = std::wcstof(text, &end);
        if (!length || end == text || *end || !std::isfinite(amount) || amount <= 0) {
            MessageBeep(MB_ICONWARNING);
            SendMessageW(zoomInput_, EM_SETSEL, 0, -1);
            return;
        }
    }
    ShowWindow(zoomInput_, SW_HIDE);
    if (refocus) SetFocus(canvasWindow());
    if (amount > 0 && hasImage() && !loading_) {
        const auto size = canvasSize();
        const auto zoomScale = currentZoom();
        if (zoomScale > 0) zoom((amount / 100) / zoomScale, {size.x / 2, size.y / 2});
    }
    invalidateBar();
}

LRESULT CALLBACK App::zoomInputProc(HWND control, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
    auto* self = reinterpret_cast<App*>(data);
    if (message == WM_GETDLGCODE) return DLGC_WANTALLKEYS;
    if (message == WM_KEYDOWN && (wp == VK_RETURN || wp == VK_ESCAPE || wp == VK_TAB)) {
        self->closeZoomInput(wp == VK_RETURN, true);
        return 0;
    }
    if (message == WM_CHAR && (wp == VK_RETURN || wp == VK_ESCAPE || wp == VK_TAB)) return 0;
    if (message == WM_KILLFOCUS) self->closeZoomInput(false, false);
    if (message == WM_NCDESTROY) RemoveWindowSubclass(control, zoomInputProc, id);
    return DefSubclassProc(control, message, wp, lp);
}

LRESULT CALLBACK App::zoomSliderProc(HWND slider, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
    auto* self = reinterpret_cast<App*>(data);
    const auto trackPointer = [&] {
        const RECT track = self->zoomTrack();
        const int x = std::clamp<LONG>(GET_X_LPARAM(lp), track.left, track.right);
        self->setSliderZoom(MulDiv(x - track.left, zoomSliderMax, track.right - track.left));
    };
    switch (message) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const HDC dc = BeginPaint(slider, &paint);
        if (!IsRectEmpty(&paint.rcPaint))
            paintBuffered(dc, paint.rcPaint, [&](HDC target) { self->paintZoomSlider(target); });
        EndPaint(slider, &paint);
        return 0;
    }
    case WM_PRINTCLIENT: self->paintZoomSlider(reinterpret_cast<HDC>(wp)); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        if (!IsWindowEnabled(slider)) return 0;
        SetFocus(slider);
        SetCapture(slider);
        self->showOverlayToolbar();
        trackPointer();
        InvalidateRect(slider, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE:
        self->pointerOverToolbar();
        if (GetCapture() == slider) trackPointer();
        return 0;
    case WM_LBUTTONUP:
        if (GetCapture() == slider) {
            trackPointer();
            ReleaseCapture();
        }
        return 0;
    case WM_MOUSEWHEEL: case WM_CONTEXTMENU:
        return SendMessageW(self->window, message, wp, lp);
    case WM_CANCELMODE:
        if (GetCapture() == slider) ReleaseCapture();
        break;
    case WM_CAPTURECHANGED: case WM_SETFOCUS: case WM_KILLFOCUS: case WM_UPDATEUISTATE:
        InvalidateRect(slider, nullptr, FALSE);
        break;
    case WM_NCDESTROY:
        RemoveWindowSubclass(slider, zoomSliderProc, id);
        break;
    }
    return DefSubclassProc(slider, message, wp, lp);
}

} // namespace ippview::viewer
