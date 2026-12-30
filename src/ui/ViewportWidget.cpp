#include "ui/ParticleDisplay.h"
#include "ui/PointCloudDisplay.h"
#include "ui/SplatDisplay.h"
#include "core/Log.h"
#include "core/Release.h"
#include "ui/ViewportWidgetDetail.h"

#include "io/SceneFile.h"
#include "render/Surface.h"
#include "scene/LightingChannels.h"
#include "scene/SceneIndex.h"
#include "scene/Turntable.h"
#include "scene/ViewState.h"
#include "ui/CameraBookmarks.h"
#include "ui/DroneCamera.h"
#include "ui/GeometrySnap.h"
#include "ui/ViewportDisplay.h"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QScreen>
#include <QTimer>

namespace lila::ui
{
/** The width of the view the grid adapts to, cm: at the center of interest in a perspective view. */
static double gridViewWidth(const Camera& c)
{
    return c.ortho ? c.orthoWidth : 2.0 * c.filmExtents().x * c.distance;
}

namespace
{
scene::viewState::ActiveCamera activeCameraOf(const Camera& camera, double aspect)
{
    scene::viewState::ActiveCamera c;
    c.world = glm::inverse(camera.view());
    c.orthographic = camera.ortho;
    const glm::dvec2 extents = camera.viewExtents(aspect);
    if (camera.ortho)
        c.orthoSize = extents * 2.0;
    else
    {
        c.horizontalFov = 2.0 * std::atan(extents.x);
        c.verticalFov = 2.0 * std::atan(extents.y);
    }
    return c;
}

/** The viewport's clear colour in sRGB: the user's preference, else the theme's. */
glm::vec3 viewportBackground()
{
    const glm::vec4 themeBg = themeSrgb("viewportBackground", glm::vec4(0.30f, 0.30f, 0.30f, 1.0f));
    auto bg = PrefStore::get().value("general", "/viewport/background", json::array({themeBg.r, themeBg.g, themeBg.b}));
    if (bg.is_array() && bg.size() == 3)
        return {bg[0].get<float>(), bg[1].get<float>(), bg[2].get<float>()};
    return glm::vec3(themeBg);
}
} // namespace

using namespace viewportDetail;

ViewportWidget::ViewportWidget(QWidget* parent) : QWidget(parent)
{
    io::setEvaluateOnLoad(true);
    setAttribute(Qt::WA_NativeWindow);
    setAttribute(Qt::WA_PaintOnScreen);
    setAttribute(Qt::WA_NoSystemBackground);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true); // manipulator hover
    setCursor(Qt::ArrowCursor);
    setMinimumSize(64, 64);
    setProperty("hotkeyContext", "viewport");
    deletion::claimScene(this);
    setAcceptDrops(true);
    static int panels = 0;
    mHudPanel = panels++;
    viewportRenderers::setRedraw(mHudPanel, [this] { requestFrame(); });
    viewportRenderers::setRefreshRate(mHudPanel, [this] { return screen() ? screen()->refreshRate() : 0.0; });

    mCamera.zUp = PrefStore::get().value<std::string>("general", "/scene/upAxis", "y") == "z";

    mGraphListener = scene::Graph::current().addListener([this](scene::Change c, scene::NodeId id) {
        // Synchronous, so a scene load that clears and then restores the view's camera ends on the restored one.
        if (mLookThrough != scene::kNoNode && (c == scene::Change::Cleared || (c == scene::Change::Deleted && id == mLookThrough)))
        {
            mCameraEdit.reset();
            setView(mReturnView);
        }
        if (c == scene::Change::Cleared && mIsolation.active())
        {
            mIsolation.clear();
            scene::isolation::notifyChanged();
        }
        // Nodes made while the active view isolates join it, so a curve drawn or primitive placed there stays visible.
        // Undo/redo restoring a node is not making one.
        if (c == scene::Change::Created && mIsolation.active() && scene::isolation::active() == &mIsolation && !UndoStack::get().replaying())
        {
            mIsolation.nodes.insert(id);
            mIsolation.touch();
        }
        requestFrame();
    });
    mWheelCommit = new QTimer(this);
    mWheelCommit->setSingleShot(true);
    mWheelCommit->setInterval(500);
    connect(mWheelCommit, &QTimer::timeout, this, [this] { commitCameraEdit(); });
    // Kept mesh draws are rebuilt after anything but a camera move or a graph edit, which they track per node.
    mToolListener = tools::addListener([this] {
        ++mDisplayEpoch;
        requestFrame();
    });
    mSnapSurfaceListener = surfaceSnap::addListener([this] { requestFrame(); });
    mComponentListener = scene::components::addListener([this] { requestFrame(); });
    // Display layers hide on playback: starting or stopping changes what is drawn without changing the time.
    mPlaybackListener = scene::anim::addPlaybackListener([this] {
        ++mDisplayEpoch;
        requestFrame();
    });
    mViewportToolListener = viewportTools::addListener([this] {
        ++mDisplayEpoch;
        requestFrame();
    });
    mToolFrameListener = viewportTools::addFrameListener([this] { requestFrame(); });
    mGizmoListener = gizmos::addListener([this] {
        syncGizmos();
        updateCursor();
        requestFrame();
    });
    mArrangeListener = bake::arrange::addListener([this] {
        ++mDisplayEpoch;
        requestFrame();
    });
    mInheritListener = scene::isolation::addInheritListener([this](const std::vector<scene::NodeId>& made, const std::vector<scene::NodeId>& from) {
        if (scene::isolation::inheritInto(mIsolation, made, from))
            setIsolation(std::move(mIsolation));
    });
    mHandlerListener = selectionHandlers::addListener([this] {
        mHandlerHover.reset();
        requestFrame();
    });
    // Changing the time only dirties the graph; nothing else asks for a frame.
    onTimeChanged(this, [this] { requestFrame(); });
    mRenderSettingsListener = scene::addRenderSettingsListener([this] {
        ++mDisplayEpoch;
        syncCameraSettings();
        requestFrame();
    });
    syncCameraSettings();
    mPrefListener = PrefStore::get().onChanged([this](const std::string& file) {
        ++mDisplayEpoch;
        if (file != "general")
            return;
        mCamera.zUp = PrefStore::get().value<std::string>("general", "/scene/upAxis", "y") == "z";
        // Display modes, toggles and environment settings all live in this file.
        requestFrame();
    });
}

ViewportWidget::~ViewportWidget()
{
    cursorBadges::publish(this, {});
    viewportRenderers::release(mHudPanel);
    scene::Graph::current().removeListener(mGraphListener);
    PrefStore::get().removeOnChanged(mPrefListener);
    tools::removeListener(mToolListener);
    surfaceSnap::removeListener(mSnapSurfaceListener);
    scene::components::removeListener(mComponentListener);
    scene::anim::removePlaybackListener(mPlaybackListener);
    viewportTools::removeListener(mViewportToolListener);
    viewportTools::removeListener(mToolFrameListener);
    gizmos::removeListener(mGizmoListener);
    selectionHandlers::removeListener(mHandlerListener);
    bake::arrange::removeListener(mArrangeListener);
    scene::removeRenderSettingsListener(mRenderSettingsListener);
    scene::isolation::removeInheritListener(mInheritListener);
    if (mId)
        render::Renderer::get().removeViewport(mId);
}

std::string ViewportWidget::historyKey() const
{
    return mLookThrough != scene::kNoNode ? "#" + std::to_string(mLookThrough) : mViewName;
}

CameraView ViewportWidget::cameraView() const
{
    CameraView v{historyKey(), mCamera.target, mCamera.distance, mCamera.yaw, mCamera.pitch, mCamera.orthoWidth};
    if (const scene::Node* n = scene::Graph::current().node(mLookThrough))
    {
        v.node = true;
        v.translate = n->as<glm::dvec3>(scene::Transform::kTranslate);
        v.rotate = n->as<glm::dvec3>(scene::Transform::kRotate);
        v.scale = n->as<glm::dvec3>(scene::Transform::kScale);
        v.orthoWidth = n->as<double>(scene::Camera::kOrthographicWidth);
    }
    return v;
}

void ViewportWidget::applyCameraView(const CameraView& v)
{
    if (v.view != historyKey())
        return;
    if (v.node)
    {
        scene::Graph& g = scene::Graph::current();
        if (!g.node(mLookThrough))
            return;
        UndoStack& u = UndoStack::get();
        bool was = u.enabled();
        u.setEnabled(false);
        g.setValue({mLookThrough, scene::Transform::kTranslate, -1}, v.translate);
        g.setValue({mLookThrough, scene::Transform::kRotate, -1}, v.rotate);
        g.setValue({mLookThrough, scene::Transform::kScale, -1}, v.scale);
        g.setValue({mLookThrough, scene::Camera::kOrthographicWidth, -1}, v.orthoWidth);
        u.setEnabled(was);
        io::markModified();
        mCamera.distance = v.distance;
    }
    else
    {
        mCamera.target = v.target;
        mCamera.distance = v.distance;
        mCamera.yaw = v.yaw;
        mCamera.pitch = v.pitch;
        mCamera.orthoWidth = v.orthoWidth;
    }
    requestFrame();
    Q_EMIT viewStateChanged();
}

void ViewportWidget::recordCamera(const CameraView& before, uint64_t gesture)
{
    // Only moves are camera undo steps, on the camera that moved; switching cameras is not one.
    if (mCameraRestoring || before.view != historyKey())
        return;
    mCameraHistories[before.view].record(before, cameraView(), gesture, nowMs());
    io::uiChanged("viewports");
}

void ViewportWidget::cameraUndo()
{
    commitCameraEdit();
    if (auto v = mCameraHistories[historyKey()].undo(cameraView()))
    {
        applyCameraView(*v);
        io::uiChanged("viewports");
    }
}

void ViewportWidget::cameraRedo()
{
    commitCameraEdit();
    if (auto v = mCameraHistories[historyKey()].redo(cameraView()))
    {
        applyCameraView(*v);
        io::uiChanged("viewports");
    }
}

QSize ViewportWidget::pixelSize() const
{
    qreal dpr = devicePixelRatioF();
    return {std::max(1, int(width() * dpr)), std::max(1, int(height() * dpr))};
}

double ViewportWidget::aspect() const
{
    QSize s = pixelSize();
    return double(s.width()) / double(s.height());
}

void ViewportWidget::showEvent(QShowEvent* e)
{
    QWidget::showEvent(e);
    if (!mId && render::Renderer::get().running())
    {
        QSize s = pixelSize();
        mId = render::Renderer::get().addViewport(uintptr_t(winId()), s.width(), s.height());
    }
    requestFrame();
}

void ViewportWidget::resizeEvent(QResizeEvent* e)
{
    QWidget::resizeEvent(e);
    if (mId)
    {
        QSize s = pixelSize();
        render::Renderer::get().resize(mId, s.width(), s.height());
    }
    submit();
    // The native window can settle after the event (dock layout restore); a second frame picks up its final size.
    requestFrame();
}

void ViewportWidget::paintEvent(QPaintEvent*)
{
    if (!mId || render::Renderer::get().stats(mId).frames == 0)
        fillBeforeFirstFrame();
    requestFrame();
}

void ViewportWidget::fillBeforeFirstFrame()
{
    const glm::vec3 bg = viewportBackground();
    render::fillWindow(uintptr_t(winId()), bg.r, bg.g, bg.b);
}

bool ViewportWidget::event(QEvent* e)
{
    // Native child windows don't get a paint after un-minimize on every platform.
    if (e->type() == QEvent::WindowStateChange || e->type() == QEvent::UpdateRequest)
        requestFrame();
    if (e->type() == QEvent::Leave)
        clearPreselect();
    if (e->type() == QEvent::Leave)
        hoverIssues(std::nullopt);
    if (e->type() == QEvent::ToolTip && issueToolTip(static_cast<QHelpEvent*>(e)))
        return true;
    if (e->type() == QEvent::FocusOut)
    {
        mTabHeld = false;
        mTabUnder.reset();
    }
    // Modifiers drive cursor badges (Shift clone drag) and tool readouts (weight paint's inspect), which redraw only with a frame.
    if (e->type() == QEvent::KeyPress || e->type() == QEvent::KeyRelease)
        if (auto* k = static_cast<QKeyEvent*>(e);
            (k->key() == Qt::Key_Shift || k->key() == Qt::Key_Control || k->key() == Qt::Key_Alt) && !k->isAutoRepeat())
            requestFrame();
    // Tab is a held modifier for drag selection here, not focus navigation. Viewport tools (Retopo Draw) keep their own Tab.
    if (e->type() == QEvent::ShortcutOverride || e->type() == QEvent::KeyPress || e->type() == QEvent::KeyRelease)
        if (auto* k = static_cast<QKeyEvent*>(e); k->key() == Qt::Key_Tab || k->key() == Qt::Key_Backtab)
        {
            if (e->type() == QEvent::KeyRelease && !k->isAutoRepeat())
            {
                mTabHeld = false;
                mTabUnder.reset();
                requestFrame();
            }
            if (viewportTools::leftSelects())
            {
                if (e->type() == QEvent::KeyPress && !k->isAutoRepeat())
                {
                    mTabHeld = true;
                    updateTabHover(mapFromGlobal(QCursor::pos().toPointF()));
                }
                e->accept();
                return true;
            }
        }
    return QWidget::event(e);
}

void ViewportWidget::leaveEvent(QEvent* e)
{
    // Drops the cursor badges from the view the cursor left.
    requestFrame();
    QWidget::leaveEvent(e);
}

namespace
{
double smoothingPref(const char* key) { return std::clamp(PrefStore::get().value<double>("general", key, 0.0), 0.0, 1.0); }
double lookSmoothing() { return smoothingPref(viewportDisplay::kCameraLookSmoothing); }
double moveSmoothing() { return smoothingPref(viewportDisplay::kCameraMoveSmoothing); }
// Camera smoothing is off until its playback is reliable; the prefs and the drone popover rows are commented out with it.
double cameraSmoothing() { return 0.0; /* std::max(lookSmoothing(), moveSmoothing()); */ }

/** Milliseconds on a steady clock, with sub-millisecond resolution for spacing camera samples. */
double sampleClockMs()
{
    static QElapsedTimer clock = [] {
        QElapsedTimer t;
        t.start();
        return t;
    }();
    return double(clock.nsecsElapsed()) / 1e6;
}

/** The shortest turn from a to b, degrees. */
double angleToward(double a, double b) { return std::remainder(b - a, 360.0); }

bool sameView(const Camera& a, const Camera& b)
{
    return a.target == b.target && a.distance == b.distance && a.yaw == b.yaw && a.pitch == b.pitch && a.focalLength == b.focalLength &&
           a.orthoWidth == b.orthoWidth;
}

/** The two samples around t and how far between them t is; before the first and after the last, that sample holds. */
template <class Samples> std::tuple<const Camera*, const Camera*, double> around(const Samples& s, double t)
{
    if (t <= s.front().ms)
        return {&s.front().camera, &s.front().camera, 0.0};
    for (size_t i = 1; i < s.size(); ++i)
        if (t <= s[i].ms)
            return {&s[i - 1].camera, &s[i].camera, (t - s[i - 1].ms) / std::max(s[i].ms - s[i - 1].ms, 1e-3)};
    return {&s.back().camera, &s.back().camera, 1.0};
}

/**
 * A playback delay moved toward want slowly enough (a quarter of the time passed) that playback time only ever runs
 * forward, so a change in the input's pace never pulls the view back.
 */
double settleDelay(double current, double want, double dtMs)
{
    const double step = 0.25 * dtMs;
    return current + std::clamp(want - current, -step, step);
}
} // namespace

const Camera& ViewportWidget::shownCamera()
{
    // Off, or a change no playback can bridge: the camera as it is.
    if (cameraSmoothing() <= 0.0 || !mShownValid || mShownCamera.ortho != mCamera.ortho || mShownCamera.free != mCamera.free ||
        mShownCamera.zUp != mCamera.zUp)
        return mCamera;
    return mShownCamera;
}

void ViewportWidget::startCameraEase()
{
    const double now = sampleClockMs();
    if (!mShownValid || mCameraSamples.empty() || mShownCamera.ortho != mCamera.ortho || mShownCamera.free != mCamera.free ||
        mShownCamera.zUp != mCamera.zUp)
    {
        mShownCamera = mCamera;
        mShownValid = true;
        mCameraSamples.assign(1, {now, mCamera});
        return;
    }
    if (sameView(mCameraSamples.back().camera, mCamera))
        return;
    const double gap = now - mCameraSamples.back().ms;
    if (gap > 4.0 * mInputIntervalMs + 50.0)
    {
        // Starting after a pause: the old state held until one interval ago, so motion ramps in instead of jumping.
        const Camera held = mCameraSamples.back().camera;
        mCameraSamples.assign(1, {now - mInputIntervalMs, held});
    }
    else
    {
        // How often updates arrive while moving, and how unevenly: the delay that keeps playback between two samples.
        const double g = std::clamp(gap, 1.0, 100.0);
        mInputSpreadMs += (std::abs(g - mInputIntervalMs) - mInputSpreadMs) * 0.1;
        mInputIntervalMs += (g - mInputIntervalMs) * 0.1;
    }
    mCameraSamples.push_back({now, mCamera});
    while (mCameraSamples.size() > 2 && mCameraSamples[1].ms < now - 500.0)
        mCameraSamples.pop_front();
    if (!mEaseTimer)
    {
        mEaseTimer = new QTimer(this);
        mEaseTimer->setTimerType(Qt::PreciseTimer);
        connect(mEaseTimer, &QTimer::timeout, this, [this] { easeCamera(); });
    }
    if (mEaseTimer->isActive())
        return;
    const QScreen* screen = window() && window()->screen() ? window()->screen() : QGuiApplication::primaryScreen();
    mEaseTimer->setInterval(std::max(2, int(1000.0 / std::max(screen ? screen->refreshRate() : 60.0, 30.0))));
    mEaseTimer->start();
    easeCamera();
}

void ViewportWidget::easeCamera()
{
    if (cameraSmoothing() <= 0.0 || mCameraSamples.empty())
    {
        mShownCamera = mCamera;
        if (mEaseTimer)
            mEaseTimer->stop();
        return;
    }
    // Smoothing 1 plays back far enough behind to cover the long gaps between updates (their mean plus three spreads),
    // 0.5 half that; interpolating only between updates that have arrived keeps the motion continuous.
    const double cover = std::clamp(mInputIntervalMs + 3.0 * mInputSpreadMs, 4.0, 80.0);
    const double now = sampleClockMs(), dt = mPlaybackLastMs > 0.0 ? std::clamp(now - mPlaybackLastMs, 0.0, 100.0) : 0.0;
    mPlaybackLastMs = now;
    mLookDelayMs = settleDelay(mLookDelayMs, lookSmoothing() * cover, dt);
    mMoveDelayMs = settleDelay(mMoveDelayMs, moveSmoothing() * cover, dt);
    const double lookDelay = mLookDelayMs, moveDelay = mMoveDelayMs;
    Camera& s = mShownCamera;
    s = mCamera;
    {
        const auto [a, b, f] = around(mCameraSamples, now - moveDelay);
        s.target = a->target + (b->target - a->target) * f;
        s.distance = std::exp(std::log(std::max(a->distance, 1e-6)) + (std::log(std::max(b->distance, 1e-6)) - std::log(std::max(a->distance, 1e-6))) * f);
        s.orthoWidth = std::exp(std::log(std::max(a->orthoWidth, 1e-6)) + (std::log(std::max(b->orthoWidth, 1e-6)) - std::log(std::max(a->orthoWidth, 1e-6))) * f);
        s.focalLength = a->focalLength + (b->focalLength - a->focalLength) * f;
    }
    {
        const auto [a, b, f] = around(mCameraSamples, now - lookDelay);
        s.yaw = a->yaw + angleToward(a->yaw, b->yaw) * f;
        s.pitch = a->pitch + (b->pitch - a->pitch) * f;
    }
    // Caught up once both playback times have passed the newest sample.
    if (now - std::max(lookDelay, moveDelay) >= mCameraSamples.back().ms)
    {
        s = mCamera;
        mEaseTimer->stop();
        mPlaybackLastMs = 0.0;
    }
    submit();
}

void ViewportWidget::requestFrame()
{
    if (cameraSmoothing() > 0.0)
        startCameraEase();
    else
        mShownValid = false;
    if (mFrameQueued)
        return;
    mFrameQueued = true;
    // A mouse can report a thousand moves a second; a frame built before the last one was taken to be drawn only replaces
    // it, so it waits for the display's pace. Otherwise it is built now, with the newest cursor.
    int wait = 0;
    if (mId && render::Renderer::get().framePending(mId))
    {
        const double hz = screen() ? std::max(screen()->refreshRate(), 30.0) : 60.0;
        const std::chrono::duration<double, std::milli> since = std::chrono::steady_clock::now() - mLastSubmit;
        wait = std::max(0, int(1000.0 / hz - since.count()));
    }
    QTimer::singleShot(wait, Qt::PreciseTimer, this, [this] {
        mFrameQueued = false;
        submit();
    });
}

void ViewportWidget::updateCursor()
{
    if (drone::applyCursor(this))
        return;
    if (mFramePickArmed)
    {
        if (cursor().shape() != Qt::CrossCursor)
            setCursor(Qt::CrossCursor);
        return;
    }
    if (hoveredIssueRow() || sceneLights::badgeRect(this, width()).contains(mapFromGlobal(QCursor::pos().toPointF())))
    {
        if (cursor().shape() != Qt::PointingHandCursor)
            setCursor(Qt::PointingHandCursor);
        return;
    }
    if (ViewportTool* tool = viewportTools::active())
    {
        QCursor want = tool->cursor().value_or(QCursor(Qt::ArrowCursor));
        QCursor have = cursor();
        if (want.shape() != have.shape() || (want.shape() == Qt::BitmapCursor && want.pixmap().cacheKey() != have.pixmap().cacheKey()))
            setCursor(want);
        return;
    }
    // Set explicitly: the native viewport window otherwise keeps whatever cursor it was entered with, like a text caret.
    Gizmo* gz = currentGizmo();
    Qt::CursorShape shape = mNodeHandles.dragging()   ? Qt::ClosedHandCursor
                            : mNodeHandles.hovering() ? Qt::PointingHandCursor
                            : !gz                    ? Qt::ArrowCursor
                            : gz->dragging()       ? Qt::ClosedHandCursor
                            : gz->hoveringLocked() ? Qt::ForbiddenCursor
                            : gz->hovering()       ? Qt::OpenHandCursor
                                                   : Qt::ArrowCursor;
    if (cursor().shape() != shape)
        setCursor(shape);
}

void ViewportWidget::submit()
{
    LILA_ZONE();
    updateCursor();

    syncLookThrough();
    if (!mId)
        return;
    // A load pumps events; drawing then would evaluate the half-read scene, only for the rest of the load to dirty it again.
    if (io::loading())
    {
        if (!std::exchange(mLoadWaitQueued, true))
            QTimer::singleShot(100, this, [this] {
                mLoadWaitQueued = false;
                submit();
            });
        return;
    }
    mLastSubmit = std::chrono::steady_clock::now();
    render::Renderer::get().submit(mId, buildFrame(nullptr));
}

render::FrameState ViewportWidget::renderFrame(const RenderView& view)
{
    return buildFrame(&view);
}

render::FrameState ViewportWidget::captureFrame(const CaptureLook& look)
{
    const scene::componentPick::Hover preselect = std::exchange(mPreselect, {});
    mCapture = &look;
    render::FrameState s = buildFrame(nullptr);
    mCapture = nullptr;
    mPreselect = preselect;
    return s;
}

render::FrameState ViewportWidget::buildFrame(const RenderView* rv)
{
    LILA_ZONE();
    const release::Hold holdReleases;
    const Camera& camera = rv ? rv->camera : shownCamera();
    const double viewAspect = rv ? double(rv->width) / double(std::max(rv->height, 1)) : mCapture ? mCapture->aspect : aspect();
    scene::Graph& g = scene::Graph::current();
    if (!rv && !mCapture && cameraBookmarks::activeView() == this)
        scene::viewState::setActiveCamera(activeCameraOf(camera, viewAspect));
    g.evaluate();
    const bool inherit = scene::inheritVisibility();

    render::FrameState s;
    if (!rv && !mCapture)
        render::Renderer::get().reuseBuffers(mId, s);
    s.view = camera.view();
    s.proj = camera.proj(viewAspect);
    s.eye = camera.eye();
    s.zUp = camera.zUp;
    s.cameraRelative = PrefStore::get().value<bool>("general", viewportDisplay::kCameraRelative, true);
    s.background = viewportBackground();
    {
        LILA_ZONE_N("buildFrame settings");
        const PrefStore& p = PrefStore::get();
        s.envPath = environments::resolve(p.value<std::string>("general", "/viewport/env/path", ""));
        s.envRotation = p.value<float>("general", "/viewport/env/rotation", 0.0f) + float(scene::turntable::environmentTurn(scene::Graph::current()));
        s.envIntensity = environments::intensity();
        s.envBackground = p.value<bool>("general", "/viewport/env/background", true);
        s.envBlur = p.value<float>("general", "/viewport/env/blur", 0.6f);
        s.envSaturation = p.value<float>("general", "/viewport/env/saturation", 0.0f);
        s.envLightSaturation = p.value<float>("general", environments::kLightSaturation, 1.0f);
        s.envBackgroundExposure = p.value<float>("general", "/viewport/env/backgroundExposure", 0.25f);
        // Orthographic views use the flat backdrop, like Maya's; an environment has no single direction there.
        if (camera.ortho)
            s.envBackground = false;
        s.groundShadow = p.value<float>("general", "/viewport/groundShadow", 0.5f);
        s.ambientOcclusion = p.value<bool>("general", "/viewport/ao/enabled", true);
        s.aoRadius = p.value<float>("general", "/viewport/ao/radius", 30.0f);
        s.aoIntensity = p.value<float>("general", "/viewport/ao/intensity", 1.0f);
        s.aoFast = p.value<std::string>("general", "/viewport/ao/mode", "accurate") == "fast";
        s.aoRayTraced = p.value<std::string>("general", "/viewport/ao/mode", "accurate") == "raytraced";
        {
            LILA_ZONE_N("buildFrame display settings");
            viewportDisplay::apply(s);
        }
        if (rv)
        {
            if (rv->lens)
                viewportDisplay::applyLens(s, *rv->lens);
        }
        else if (const scene::Node* cam = mLookThrough != scene::kNoNode ? g.node(mLookThrough) : nullptr; cam && cam->type().isA("camera"))
            viewportDisplay::applyLens(s, scene::camera::lens(*cam));
        viewportDisplay::applyCurveWidths(s, devicePixelRatioF());
        if (!rv && !mCapture)
            displayAids::apply(s, mHudPanel);
    }
    if (!rv && !mCapture)
    {
        viewportRenderers::Request req;
        const QSize px = pixelSize();
        req.width = px.width();
        req.height = px.height();
        req.view = viewInfo();
        req.nearClip = mCamera.nearPlane();
        req.farClip = mCamera.farClip.value_or(mCamera.ortho ? mCamera.distance * 2.0 + 1e5 : 0.0);
        req.time = g.time();
        req.exposure = s.exposure;
        req.gamma = s.gamma;
        viewportRenderers::apply(mHudPanel, std::move(req), s);
    }

    // Like Maya, everything under a selected transform highlights too, a step dimmer.
    std::unordered_set<scene::NodeId> underSelection;
    const bool highlight = !rv && (!mCapture || mCapture->selection) && viewportDisplay::highlightSelection();
    if (highlight)
    {
        LILA_ZONE_N("buildFrame selection sets");
        for (scene::NodeId id : g.selection())
            for (scene::NodeId d : g.descendants(id))
                underSelection.insert(d);
    }

    const bool aids = !rv && !mCapture && displayAids::anyDrawn(mHudPanel);
    std::vector<displayAids::MeshEntry> aidMeshes;
    {
        // The HUD counts skip the same hidden levels, so they share this frame's set.
        mLodHidden = scene::lod::hidden(g, lodDisplay::view(mHudPanel, viewInfo()));
        size_t key = mLodHidden.size();
        for (scene::NodeId id : mLodHidden)
            key += std::hash<scene::NodeId>()(id) * 0x9E3779B97F4A7C15ull;
        mLodHiddenKey = key;
    }
    drawMeshNodes(s, rv, mLodHidden, underSelection, highlight, aids ? &aidMeshes : nullptr);
    viewportDisplay::applyInk(s, rv != nullptr, rv ? glm::vec2(float(rv->width), float(rv->height)) : glm::vec2(pixelSize().width(), pixelSize().height()));
    {
        ViewInfo cloudView;
        cloudView.view = s.view;
        cloudView.proj = s.proj;
        cloudView.eye = s.eye;
        cloudView.width = rv ? double(rv->width) : width();
        cloudView.height = rv ? double(rv->height) : height();
        cloudView.ortho = camera.ortho;
        const double heightPx = rv ? double(rv->height) : double(pixelSize().height());
        const glm::vec3 selected(themeLinear("wireSelected", kSelectedColor)), hot(themeLinear("wirePreselect", kPreselectColor));
        pointCloudDisplay::draw(
            s, cloudView, heightPx, g,
            [&](scene::NodeId id) { return id != mLookThrough && scene::effectivelyVisible(g, id) && mIsolation.shows(id) && !mLodHidden.contains(id); },
            [&](scene::NodeId id) {
                if (!highlight)
                    return glm::vec3(0.0f);
                return g.isSelected(id) ? selected : mPreselect.mode == scene::ComponentMode::Object && mPreselect.node == id ? hot : glm::vec3(0.0f);
            },
            rv != nullptr);
        particleDisplay::draw(
            s, g, [&](scene::NodeId id) { return id != mLookThrough && scene::effectivelyVisible(g, id) && mIsolation.shows(id) && !mLodHidden.contains(id); },
            [&](scene::NodeId id) {
                if (!highlight)
                    return glm::vec3(0.0f);
                return g.isSelected(id) ? selected : mPreselect.mode == scene::ComponentMode::Object && mPreselect.node == id ? hot : glm::vec3(0.0f);
            });
        splatDisplay::draw(
            s, cloudView, g,
            [&](scene::NodeId id) { return id != mLookThrough && scene::effectivelyVisible(g, id) && mIsolation.shows(id) && !mLodHidden.contains(id); },
            [&](scene::NodeId id) {
                if (!highlight)
                    return glm::vec3(0.0f);
                return g.isSelected(id) ? selected : mPreselect.mode == scene::ComponentMode::Object && mPreselect.node == id ? hot : glm::vec3(0.0f);
            },
            rv != nullptr);
    }
    // A render is the scene alone: no components, tools, locators, grid or HUD.
    if (rv)
    {
        s.grid = false;
        return s;
    }
    if (mCapture)
    {
        if (mCapture->components)
            drawCapturedComponents(s, mCapture->selection);
        return s;
    }

    drawComponents(s);
    drawPreselect(s);
    drawHandlerHover(s);
    OverlayPainter painter(s.overlayTris, devicePixelRatioF());
    painter.setClip(QRectF(0, 0, width(), height()));
    {
        constexpr int kCols = 8, kRows = 6;
        auto probe = render::Renderer::get().environmentProbe(s.envPath);
        OverlayPainter::classifyBackdrop(render::backdropLuminance(s, probe.get(), kCols, kRows), mBackdropBright);
        painter.setBackdrop(mBackdropBright, kCols, kRows, QSizeF(width(), height()));
    }
    drawGate(painter);
    const ViewInfo view = viewInfo();
    const scene::sceneIndex::Hierarchy& hierarchy = scene::sceneIndex::hierarchy(g, inherit);
    if (aids)
    {
        // Only the bounding box aid draws for curves, and their bounds go through every point.
        if (displayAids::on(mHudPanel, displayAids::Aid::BoundingBoxes))
            for (scene::Node* n : scene::sceneIndex::matching(g, "pointProvider", [](const scene::Node& n) { return scene::components::pointProvider(n); }))
                if (const scene::NodeId id = n->id(); id != mLookThrough && hierarchy.visible(id) && mIsolation.shows(id) && scene::selectionMask::shown(*n))
                    aidMeshes.push_back({nullptr, shownWorld(*n), scene::objectBounds(g, id)});
        displayAids::draw(s, painter, view, mHudPanel, aidMeshes, devicePixelRatioF());
    }
    // Locators and extension node types. Highlighted draws last: with an equal-depth test the later line wins, so a
    // selected locator sitting exactly on an unselected one stays visible.
    const std::vector<scene::Node*>& drawn = scene::sceneIndex::matching(g, "drawOverride" + std::to_string(drawOverrides::version()), [](const scene::Node& n) {
        const drawOverrides::DrawOverride* o = drawOverrides::forType(n.type());
        return o && o->draw;
    });
    const viewportDisplay::SelectionOrderColors order = viewportDisplay::selectionOrderColors(g);
    {
        LILA_ZONE_N("buildFrame draw overrides");
        // Ranked once, drawn plain first and selected last.
        std::array<std::vector<std::pair<scene::Node*, bool>>, 3> ranked;
        for (scene::Node* n : drawn)
        {
            const scene::NodeId id = n->id();
            if (id == mLookThrough || !hierarchy.visible(id) || !scene::selectionMask::shown(*n) || !mIsolation.shows(id))
                continue;
            const bool hot = mPreselect.mode == scene::ComponentMode::Object && mPreselect.node == id;
            ranked[highlight && g.isSelected(id) ? 2 : hot || underSelection.contains(id) ? 1 : 0].emplace_back(n, hot);
        }
        const glm::vec4 plainWire = themeLinear("wireframe", kLocatorColor);
        // Display layer colours change with edits only; looked up per node per frame they cost a busy scene milliseconds.
        static std::unordered_map<scene::NodeId, glm::vec4> layerColors;
        static std::tuple<const scene::Graph*, uint64_t, glm::vec4> layerColorsAt{};
        if (const auto key = std::tuple{&g, g.editVersion(), plainWire}; key != layerColorsAt)
        {
            layerColors.clear();
            layerColorsAt = key;
        }
        const auto layerColorOf = [&](scene::NodeId id) {
            auto it = layerColors.find(id);
            if (it == layerColors.end())
                it = layerColors.emplace(id, layerLineColor(g, id, plainWire)).first;
            return it->second;
        };
        for (int rank = 0; rank < 3; ++rank)
            for (const auto& [n, hot] : ranked[size_t(rank)])
            {
                const scene::NodeId id = n->id();
                const drawOverrides::DrawOverride* o = drawOverrides::forType(n->type());
                using HL = drawOverrides::Highlight;
                drawOverrides::DrawContext dc{.frame = s, .painter = painter, .view = view, .node = *n};
                dc.world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix);
                dc.highlight = rank == 2 ? HL::Selected : hot ? HL::Preselected : rank == 1 ? HL::UnderSelected : HL::None;
                dc.color = rank == 2 ? themeLinear(order.other(id) ? "wireSelectedOther" : "wireSelected", kSelectedColor)
                           : hot ? themeLinear("wirePreselect", kPreselectColor)
                           : rank == 1 ? themeLinear("wireUnderSelected", kChildOfSelectedColor)
                                       : layerColorOf(id);
                o->draw(dc);
            }
    }
    renderPasses::Context passes{.frame = s, .painter = painter, .view = view, .panel = mHudPanel, .widget = this};
    renderPasses::run(renderPasses::Stage::Scene, passes);
    {
        const std::vector<viewportHooks::Drawer> drawers = viewportHooks::drawers();
        const std::vector<std::string> drawerIds = viewportHooks::drawerIds();
        for (size_t i = 0; i < drawers.size(); ++i)
        {
            if (i < drawerIds.size() && !viewOverlays::drawerShown(drawerIds[i], view.camera))
                continue;
            LILA_ZONE_N("buildFrame viewport drawer");
            if (i < drawerIds.size())
                LILA_ZONE_TEXT(drawerIds[i].data(), drawerIds[i].size());
            drawers[i](s, painter, view);
        }
    }
    if (ViewportTool* tool = viewportTools::active())
        tool->draw(s, painter, view);
    if (Gizmo* gz = drawnGizmo())
    {
        gz->setView(view);
        gz->draw(painter);
    }
    mNodeHandles.draw(painter, view);
    renderPasses::run(renderPasses::Stage::Overlay, passes);
    drawSoftSelectRadius(painter);
    if (hud::shown(mHudPanel, "originAxis"))
        hud::drawOriginAxis(s, painter, view);
    drawIssueHover(s, painter);
    drawViewIndicator(painter);
    drawViewCube(painter);
    drawViewSwitcher(painter);
    drawHud(painter);
    if (QPointF cursor = mapFromGlobal(QCursor::pos().toPointF()); rect().contains(cursor.toPoint()))
    {
        std::vector<const cursorBadges::Badge*> badges = cursorBadges::active(state(cursor));
        cursorBadges::draw(painter, cursor, badges);
        cursorBadges::publish(this, badges);
    }
    else
        cursorBadges::publish(this, {});
    renderPasses::run(renderPasses::Stage::Final, passes);
    if (painter.capped())
    {
        static bool warned = false;
        if (!std::exchange(warned, true))
            log::warn("viewport: the overlay passed {} vertices in one frame. The rest is not drawn until there is less of it", OverlayPainter::kMaxVertices);
        painter.cappedNote(QPointF(12, height() - 16));
    }
    s.gridSpacing = float(viewportDisplay::gridSteps(mCamera.ortho, gridViewWidth(mCamera)).drawn);
    // The ground grid is edge-on in side views, so they get a grid in the view plane through the origin instead.
    if (s.grid && mCamera.ortho && std::abs(glm::dot(mCamera.forward(), mCamera.up())) < 0.5)
    {
        glm::dvec3 r = mCamera.right(), u = glm::cross(r, mCamera.forward());
        glm::dvec2 ext = mCamera.viewExtents(aspect());
        double halfW = ext.x, halfH = ext.y;
        double step = viewportDisplay::gridSteps(true, gridViewWidth(mCamera)).drawn;
        // A fixed grid zoomed far out would be a solid fill of lines.
        while (2.0 * std::max(halfW, halfH) / step > 1000.0)
            step *= 10.0;
        glm::dvec3 centre = mCamera.target - mCamera.forward() * glm::dot(mCamera.target, mCamera.forward());
        double cx = glm::dot(centre, r), cy = glm::dot(centre, u);
        const double ox = glm::dot(s.gridOrigin, r), oy = glm::dot(s.gridOrigin, u);
        auto lineColor = [](double v, double stepSize) {
            bool axis = std::abs(v) < stepSize * 0.5;
            bool major = std::abs(std::fmod(std::abs(v) + stepSize * 0.5, stepSize * 10.0)) < stepSize;
            float g = axis ? 0.0f : major ? 0.045f : 0.025f; // linear grays
            return glm::vec4(g, g, g, 1.0f);
        };
        for (double x = ox + std::floor((cx - ox - halfW) / step) * step; x <= cx + halfW; x += step)
        {
            glm::vec4 c = lineColor(x - ox, step);
            s.lines.push_back({glm::dvec3(r * x + u * (cy - halfH)), c});
            s.lines.push_back({glm::dvec3(r * x + u * (cy + halfH)), c});
        }
        for (double y = oy + std::floor((cy - oy - halfH) / step) * step; y <= cy + halfH; y += step)
        {
            glm::vec4 c = lineColor(y - oy, step);
            s.lines.push_back({glm::dvec3(r * (cx - halfW) + u * y), c});
            s.lines.push_back({glm::dvec3(r * (cx + halfW) + u * y), c});
        }
    }
    if (!s.overlayTris.empty())
        s.atlas = painter.atlas();

    if (mMarquee && mLassoDrag && mLasso.size() > 1)
    {
        auto ndc = [&](glm::dvec2 p) { return glm::vec3(float(p.x / width() * 2.0 - 1.0), float(p.y / height() * 2.0 - 1.0), 0.5f); };
        // Dashes alternate light and dark so the outline reads on any background.
        constexpr double kDash = 6.0;
        const glm::vec4 shades[2] = {{0.9f, 0.9f, 0.9f, 0.95f}, {0.12f, 0.12f, 0.12f, 0.95f}};
        double run = 0.0;
        for (size_t i = 0; i < mLasso.size(); ++i)
        {
            glm::dvec2 a = mLasso[i], b = mLasso[(i + 1) % mLasso.size()];
            double len = glm::distance(a, b);
            for (double t = 0.0; t < len;)
            {
                double step = std::min(len - t, kDash - std::fmod(run, kDash));
                const glm::vec4& color = shades[int(run / kDash) % 2];
                s.overlay.push_back({ndc(a + (b - a) * (t / len)), color});
                s.overlay.push_back({ndc(a + (b - a) * ((t + step) / len)), color});
                t += step;
                run += step;
            }
        }
    }
    else if (mMarquee)
    {
        auto ndc = [&](QPointF p) {
            return glm::vec3(float(p.x() / width() * 2.0 - 1.0), float(p.y() / height() * 2.0 - 1.0), 0.5f);
        };
        glm::vec3 a = ndc(mPressPos), b = ndc(mLastPos);
        glm::vec3 c[4] = {a, {b.x, a.y, 0.5f}, b, {a.x, b.y, 0.5f}};
        const glm::vec4 color(0.9f, 0.9f, 0.9f, 0.9f);
        for (int i = 0; i < 4; ++i)
        {
            s.overlay.push_back({c[i], color});
            s.overlay.push_back({c[(i + 1) % 4], color});
        }
    }
    return s;
}

ViewInfo ViewportWidget::viewInfo() const
{
    ViewInfo v;
    v.view = mCamera.view();
    v.proj = mCamera.proj(aspect());
    v.eye = mCamera.eye();
    v.width = width();
    v.height = height();
    v.camera = mViewName;
    v.ortho = mCamera.ortho;
    v.film = mCamera.filmExtents();
    v.gridStep = viewportDisplay::gridSteps(mCamera.ortho, gridViewWidth(mCamera)).snap;
    v.isolation = &mIsolation;
    return v;
}

void ViewportWidget::wrapCursor(QPointF p)
{
    const glm::dvec2 target = gizmo::CursorWrap::target({p.x(), p.y()}, width(), height());
    if (target == glm::dvec2(p.x(), p.y()))
        return;
    const QPoint to = QPointF(target.x, target.y).toPoint();
    QCursor::setPos(mapToGlobal(to));
    mCursorWrap.warped({p.x(), p.y()}, {double(to.x()), double(to.y())});
    if (mGizmoDrag)
        mGizmoDrag->warped(QPointF(to) - p);
}

void ViewportWidget::syncGizmos()
{
    auto fit = [this](GizmoSlot& slot, const std::string& id) {
        if (slot.gizmo && slot.id == id && gizmos::find(id))
            return;
        if (slot.gizmo && mGizmoDrag == slot.gizmo.get())
        {
            mGizmoDrag->cancel();
            mGizmoDrag = nullptr;
        }
        slot.gizmo = id.empty() ? nullptr : gizmos::create(id);
        slot.id = slot.gizmo ? id : std::string();
    };
    const std::string active = gizmos::activeId();
    fit(mGizmo, active);
    fit(mDefaultGizmo, active == gizmos::kDefault ? std::string() : std::string(gizmos::kDefault));
}

Gizmo* ViewportWidget::currentGizmo()
{
    syncGizmos();
    if (mGizmoDrag)
        return mGizmoDrag;
    auto pick = [this](std::string_view mode) -> Gizmo* {
        for (GizmoSlot* slot : {&mGizmo, &mDefaultGizmo})
            if (slot->gizmo && slot->gizmo->supports(mode))
                return slot->gizmo.get();
        return nullptr;
    };
    if (ViewportTool* tool = viewportTools::active())
        if (Gizmo* gz = pick(tool->name()))
            return gz;
    return pick(tools::name(tools::current()));
}

Gizmo* ViewportWidget::drawnGizmo()
{
    Gizmo* gz = currentGizmo();
    if (!gz)
        return nullptr;
    ViewportTool* tool = viewportTools::active();
    return !tool || gz->supports(tool->name()) ? gz : nullptr;
}

ViewportState ViewportWidget::state(QPointF cursor)
{
    ViewportState st;
    st.view = viewInfo();
    st.panel = mHudPanel;
    st.cursor = cursor;
    st.gizmo = currentGizmo();
    if (ViewportTool* tool = viewportTools::active())
        st.tool = tool->name();
    st.navigating = mNav != Nav::None;
    if (mTabStroke.active())
        st.tabSelects = mTabStroke.op() != paintSelect::Stroke::Op::Remove;
    else if (mTabHeld && viewportTools::leftSelects())
    {
        Qt::KeyboardModifiers mods = QGuiApplication::queryKeyboardModifiers();
        st.tabSelects = tabSelect::modeAtPress(mTabUnder, mods & Qt::ShiftModifier, mods & Qt::ControlModifier) == tabSelect::Mode::Select;
    }
    return st;
}

std::optional<QPointF> ViewportWidget::project(const glm::dvec3& world) const
{
    glm::dvec4 clip = mCamera.proj(aspect()) * mCamera.view() * glm::dvec4(world, 1.0);
    if (clip.w <= 1e-9)
        return std::nullopt;
    return QPointF((clip.x / clip.w * 0.5 + 0.5) * width(), (clip.y / clip.w * 0.5 + 0.5) * height());
}

bool ViewportWidget::meshTouchesSelectRegion(const render::RenderMesh& rm, const glm::dmat4& world, const QRectF& box) const
{
    const size_t step = std::max<size_t>(1, rm.vertices.size() / 20000);
    for (size_t k = 0; k < rm.vertices.size(); k += step)
        if (auto p = project(glm::dvec3(world * glm::dvec4(glm::dvec3(rm.vertices[k].pos), 1.0))); p && inSelectRegion(box, *p))
            return true;
    // No sampled point inside: the region can still sit over an edge or the middle of a face.
    constexpr double kBehind = std::numeric_limits<double>::quiet_NaN();
    std::vector<glm::dvec2> screen(rm.vertices.size());
    for (size_t k = 0; k < rm.vertices.size(); ++k)
    {
        auto p = project(glm::dvec3(world * glm::dvec4(glm::dvec3(rm.vertices[k].pos), 1.0)));
        screen[k] = p ? glm::dvec2(p->x(), p->y()) : glm::dvec2(kBehind);
    }
    std::vector<glm::dvec2> tri(3);
    for (size_t i = 0; i + 2 < rm.indices.size(); i += 3)
    {
        for (int c = 0; c < 3; ++c)
            tri[c] = screen[rm.indices[i + c]];
        if (std::isnan(tri[0].x) || std::isnan(tri[1].x) || std::isnan(tri[2].x))
            continue;
        const glm::dvec2 lo = glm::min(tri[0], glm::min(tri[1], tri[2])), hi = glm::max(tri[0], glm::max(tri[1], tri[2]));
        if (hi.x < box.left() || lo.x > box.right() || hi.y < box.top() || lo.y > box.bottom())
            continue;
        if (touchesSelectRegion(box, tri))
            return true;
    }
    return false;
}

/** Offers a mesh's wire edges as candidates for the one nearest the cursor. */
static void offerEdges(geometrySnap::Nearest& nearest, const render::RenderMesh& rm, const glm::dmat4& world)
{
    auto at = [&](size_t k) { return glm::dvec3(world * glm::dvec4(glm::dvec3(rm.edgePoints[rm.edgeIndices.empty() ? k : rm.edgeIndices[k]]), 1.0)); };
    const size_t count = rm.edgeIndices.empty() ? rm.edgePoints.size() : rm.edgeIndices.size();
    for (size_t k = 0; k + 1 < count; k += 2)
        nearest.segment(at(k), at(k + 1));
}

std::vector<std::string> ViewportWidget::hitTest(QPointF a, QPointF b)
{
    LILA_ZONE();

    scene::Graph& g = scene::Graph::current();
    g.evaluate();
    const bool inherit = scene::inheritVisibility();
    QRectF box = QRectF(a, b).normalized();
    bool click = box.width() < 4 && box.height() < 4;

    json hits = json::array();
    double best = drawOverrides::kClickPixels;
    std::string bestName;
    // The nearest surface under a click, a mesh's or an override's.
    double nearest = 1e300;
    std::string nearestMesh;
    ViewInfo view = viewInfo();
    for (scene::NodeId id : g.nodes())
    {
        scene::Node* n = g.node(id);
        const drawOverrides::DrawOverride* o = drawOverrides::forType(n->type());
        if (!o || !(o->pick || o->surface) || id == mLookThrough || !viewportPickable(g, id, inherit) || !scene::selectionMask::pickable(*n) ||
            !mIsolation.shows(id))
            continue;
        const drawOverrides::PickContext pc{.view = view,
                                            .node = *n,
                                            .world = n->as<glm::dmat4>(scene::Transform::kWorldMatrix),
                                            .a = a,
                                            .b = b,
                                            .click = click,
                                            .lasso = !click && mLassoPick ? &mLasso : nullptr};
        std::optional<double> px = o->pick ? o->pick(pc) : std::nullopt;
        if (!px)
        {
            if (click && o->surface)
                if (const auto t = o->surface(pc); t && *t < nearest)
                {
                    nearest = *t;
                    nearestMesh = n->path();
                }
            continue;
        }
        // An override that only knows the lasso's bounds needs its pivot inside the lasso itself.
        if (!click && mLassoPick && !o->picksLasso)
            if (auto s = project(glm::dvec3(n->as<glm::dmat4>(scene::Transform::kWorldMatrix)[3])); !s || !inSelectRegion(box, *s))
                continue;
        if (!click)
            hits.push_back(n->path());
        else if (*px < best)
        {
            best = *px;
            bestName = n->path();
        }
    }
    // Meshes: a click takes the nearest surface under the cursor unless a locator line is right there; a box takes
    // any mesh it overlaps.
    glm::dvec3 rayO, rayD;
    view.ray(a, rayO, rayD);
    // Collision drawn as wire is clicked on its edges. Its faces count only where the click finds nothing else.
    geometrySnap::Nearest collisionEdge(a, view, drawOverrides::kClickPixels);
    std::string collisionMesh, collisionBehind;
    double collisionNearest = 1e300;
    const std::unordered_set<scene::NodeId> lodHidden = scene::lod::hidden(g, lodDisplay::view(mHudPanel, view));
    for (scene::NodeId id : g.nodes())
    {
        scene::Node* n = g.node(id);
        if (!n->type().isA("mesh") || overridden(*n) || !viewportPickable(g, id, inherit) || !scene::selectionMask::pickable(*n) ||
            !mIsolation.shows(id) || viewportHooks::hiddenInView(id) || lodHidden.contains(id))
            continue;
        scene::MeshPtr outMesh = n->as<scene::MeshPtr>(scene::MeshNode::kOutMesh);
        auto rm = renderMeshFor(outMesh);
        if (!rm || rm->vertices.empty())
            continue;
        glm::dmat4 world = shownWorld(*n);
        // Array copies pick as their array, so a click on one selects the generator rather than the source.
        const std::vector<scene::arrays::Copy> copies = scene::arrays::copiesOf(g, id);
        if (click && viewportDisplay::isCollisionWire(*n))
        {
            auto pickWire = [&](const glm::dmat4& at, const std::string& path) {
                const double before = collisionEdge.radius();
                offerEdges(collisionEdge, *rm, at);
                if (collisionEdge.radius() < before)
                    collisionMesh = path;
                if (auto t = isolate::raycast(&mIsolation, id, outMesh, at, rayO, rayD); t && t->distance < collisionNearest)
                {
                    collisionNearest = t->distance;
                    collisionBehind = path;
                }
            };
            pickWire(world, n->path());
            for (const scene::arrays::Copy& c : copies)
                pickWire(c.transform * world, g.node(c.array)->path());
            continue;
        }
        if (click)
        {
            if (auto t = isolate::raycast(&mIsolation, id, outMesh, world, rayO, rayD); t && t->distance < nearest)
            {
                nearest = t->distance;
                nearestMesh = n->path();
            }
            for (const scene::arrays::Copy& c : copies)
                if (auto t = isolate::raycast(&mIsolation, id, outMesh, c.transform * world, rayO, rayD); t && t->distance < nearest)
                {
                    nearest = t->distance;
                    nearestMesh = g.node(c.array)->path();
                }
            continue;
        }
        for (const scene::arrays::Copy& c : copies)
        {
            const std::string arrayPath = g.node(c.array)->path();
            if (std::ranges::any_of(hits, [&](const json& h) { return h.get<std::string>() == arrayPath; }))
                continue;
            if (meshTouchesSelectRegion(*rm, c.transform * world, box))
                hits.push_back(arrayPath);
        }
        if (mIsolation.isPartial(id))
        {
            // Only the isolated faces' points count toward a marquee.
            const geo::Mesh& m = *outMesh;
            auto vis = isolate::visibility(&mIsolation, id, outMesh);
            for (geo::Index p = 0; p < m.pointCapacity(); ++p)
                if (m.pointValid(p) && vis->point(p))
                    if (auto s = project(glm::dvec3(world * glm::dvec4(m.position(p), 1.0))); s && inSelectRegion(box, *s))
                    {
                        hits.push_back(n->path());
                        break;
                    }
            continue;
        }
        if (meshTouchesSelectRegion(*rm, world, box))
            hits.push_back(n->path());
    }
    // The wire is drawn on top where it lies on a surface, so it wins there too.
    if (collisionEdge.hit() && glm::dot(*collisionEdge.hit() - rayO, rayD) <= nearest * 1.005)
        nearestMesh = collisionMesh;
    else if (nearestMesh.empty())
        nearestMesh = collisionBehind;
    for (const auto& picker : viewportHooks::pickers())
        for (const viewportHooks::PickHit& h : picker(a, b, click, view))
        {
            const scene::Node* hn = findNode(h.name);
            if (hn ? !scene::selectionMask::pickable(*hn) : !scene::selectionMask::enabled(scene::selectionMask::Kind::Other))
                continue;
            if (hn && (!scene::displayLayers::pickable(g, hn->id()) || !mIsolation.shows(hn->id())))
                continue;
            if (!click)
                hits.push_back(h.name);
            else if (h.pixels < best)
            {
                best = h.pixels;
                bestName = h.name;
            }
        }
    if (click && bestName.empty() && !nearestMesh.empty())
        hits.push_back(nearestMesh);
    if (click && !bestName.empty())
        hits.push_back(bestName);
    return hits.get<std::vector<std::string>>();
}

} // namespace lila::ui
