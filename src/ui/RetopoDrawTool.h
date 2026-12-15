#pragma once

#include "render/FrameState.h"
#include "core/Export.h"

#include "geo/Bvh.h"
#include "geo/Symmetry.h"
#include "retopo/Retopo.h"
#include "retopo/RetopoCommands.h"
#include "retopo/TopologyCommands.h"
#include "scene/Plug.h"
#include "ui/ViewportTool.h"

#include <nlohmann/json.hpp>

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class QObject;

namespace lila::ui
{
/**
 * Retopo Draw: draws a new low-poly mesh on top of a live reference surface.
 *
 *   click                place a dot on the surface
 *   Shift hover/click    preview, then fill, a quad from the four dots/vertices around the cursor; with nothing to fill,
 *                        place a dot on the line from the last dot (else the last hovered vertex) snapped to the snap angle
 *   Shift drag           relax brush (Shift wheel resizes), points slide on the surface
 *   Ctrl drag            insert an edge loop across the strip under the cursor (Shift while dragging: the Knife's snap step)
 *   Tab drag             extend a strip of quads from a border edge
 *   Tab Shift drag       extrude the whole border loop the edge is on
 *   Tab Ctrl drag        extrude along the border until it turns more than the extrude angle (Tab Ctrl wheel adjusts)
 *   Ctrl Shift click     delete (Ctrl Alt click too) the face, vertex or dot under the cursor (highlighted while hovering)
 *   Ctrl Shift click an edge   delete it, joining its two faces; with Alt too, its whole edge loop
 *   MMB or LMB drag      tweak a vertex or dot along the surface; dropping a vertex on another welds them; on an edge or
 *                        face, moves it along the surface (a plain LMB click there still places a dot)
 *   Ctrl Shift MMB       make the mesh under the cursor the reference
 *   Ctrl MMB drag        move the edge loop through the edge under the cursor
 *   Esc, Q/W/E/R         leave the tool
 *
 * Targets come from retopo::resolveRetopoDraw. The retopo mesh is created with the first dot, and keeps its reference
 * connected and its dots stored, so a later session resumes on it. Every edit, dots included, is a retopoDraw* command,
 * so it undoes and echoes like any other. Symmetry follows the retopo mesh's symmetry setting. The snap angle and its
 * space (the reference object's axes or world), and the reference itself, are on the viewport toolbar while it runs.
 */
class LILA_UI_API RetopoDrawTool : public ViewportTool
{
public:
    RetopoDrawTool(scene::NodeId reference, std::string retopoName);
    ~RetopoDrawTool() override;
    const char* name() const override { return "Retopo Draw"; }

    void activate() override;
    void deactivate() override;
    bool mousePress(QMouseEvent* e, const ViewInfo& view) override;
    bool mouseMove(QMouseEvent* e, const ViewInfo& view) override;
    bool mouseRelease(QMouseEvent* e, const ViewInfo& view) override;
    bool wheel(QWheelEvent* e, const ViewInfo& view) override;
    bool keyPress(QKeyEvent* e, const ViewInfo& view) override;
    void draw(render::FrameState& s, OverlayPainter& p, const ViewInfo& view) override;
    std::optional<QCursor> cursor() const override;
    /** The readout, its keys following the modifiers held. */
    ToolStatus status(Qt::KeyboardModifiers mods) const;

    /** Tab is held; fed by the tool's application event filter since Tab never reaches the viewport. */
    void setTabDown(bool down)
    {
        mTabDown = down;
        viewportTools::requestRedraw();
    }
    /** A vertex drag is over another vertex, or meets its own mirror, and welds to it on release. */
    bool merging() const { return mMergeTarget != geo::kInvalid || mPlaneSnap; }

    /** Tab Ctrl drag's turn limit, degrees; kept in the general prefs. */
    static double extrudeAngle();
    static void setExtrudeAngle(double degrees);
    /** Shift's line snap step, degrees; kept in the general prefs. */
    static double snapAngle();
    static void setSnapAngle(double degrees);
    /** Whether Shift's line snap measures angles in the reference object's axes (else world axes). */
    static bool snapObjectSpace();
    static void setSnapObjectSpace(bool object);

    scene::NodeId reference() const { return mReference; }
    const std::string& retopoName() const { return mRetopoName; }
    /** Draws over another mesh from here on; an existing retopo mesh gets it connected as its reference (undoable). */
    bool setReference(scene::NodeId reference);

private:
    enum class Drag
    {
        None,
        Tweak,
        Move,
        DotMove,
        Relax,
        Loop,
        Extend,
        ExtendRun,
        DeleteClick,
        DeletePiece, // the second click of a Ctrl+Shift double-click: the piece the first click's face was in
        FillClick,
        DotClick,
    };

    struct Hover
    {
        geo::Index point = geo::kInvalid;
        geo::Index edge = geo::kInvalid;
        geo::Index face = geo::kInvalid;
        int dot = -1;
    };

    /** The face a Shift click would fill: world corners in order, and the dots among them. */
    struct Fill
    {
        std::vector<glm::dvec3> points;
        std::vector<int> dots;
    };

    void refresh();
    bool surfaceHit(QPointF px, const ViewInfo& view, glm::dvec3& out) const;
    glm::dvec3 onSurface(const glm::dvec3& p) const;
    /** The surface hit nearest p along +-axis, else the closest surface point. */
    glm::dvec3 onSurfaceAlong(const glm::dvec3& p, const glm::dvec3& axis) const;
    /** Where the Shift line snap puts the cursor's dot: the anchor it starts from and the snapped point on the surface. */
    std::optional<std::pair<glm::dvec3, retopo::AngleSnap>> lineSnap(QPointF px, const ViewInfo& view) const;
    std::optional<glm::dvec3> anchorWorld() const;
    void drawLineSnap(OverlayPainter& p, const ViewInfo& view) const;
    std::vector<std::optional<QPointF>> projectPoints(const ViewInfo& view) const;
    /**
     * Whether the reference under p faces away from the view by more than slack (a cosine): the far side of the head
     * seen through an opening such as a mouth slot, which picking skips unless X-Ray Reference is on.
     */
    bool facesAway(const glm::dvec3& p, const ViewInfo& view, double slack = 0.0) const;
    /** projectPoints' last answer and what it was for, so a still view with a dense mesh doesn't trace every point each frame. */
    struct ProjectedCache
    {
        std::vector<std::optional<QPointF>> points;
        glm::dmat4 viewProj{0.0};
        double width = 0.0, height = 0.0;
        scene::MeshPtr mesh;
        glm::dmat4 world{0.0};
        bool xray = false;
        double drawOffset = 0.0;
        size_t moved = 0;
        /** The same points as GPU dots, hidden where projectPoints hides them. */
        std::shared_ptr<const render::PointCloud> dots;
    };
    mutable ProjectedCache mProjected;
    /** World corners of the face the last delete click took, so a double-click can take the rest of its piece. */
    std::vector<glm::dvec3> mDeletedCorners;
    void deletePiece();
    /** Whether p is drawn and can be picked: not behind the reference, or anywhere with X-Ray Reference on. */
    bool visible(const glm::dvec3& p, const ViewInfo& view) const;
    bool behindReference(const glm::dvec3& p, const ViewInfo& view) const;
    /** Whether the reference hides face f where the ray through px meets it at distance t. */
    bool faceHiddenAt(geo::Index f, QPointF px, double t, const ViewInfo& view) const;
    /** The dot, vertex, edge and face under px; edgesOnly skips dots and vertices, so an edge is found right up to its ends. */
    Hover pick(QPointF px, const ViewInfo& view, bool edgesOnly = false) const;
    glm::dvec3 pointWorld(geo::Index p) const;

    scene::Node* retopoNode() const;
    bool deleting() const;
    /** The edges a delete click at px would dissolve: the loop with Ctrl Shift Alt, one edge with Ctrl Shift. Border edges never. */
    std::vector<geo::Index> deleteEdgesAt(QPointF px, const ViewInfo& view) const;
    std::optional<Fill> findFill(QPointF px, const ViewInfo& view) const;
    bool setDots(const std::vector<glm::dvec3>& dots);
    void placeDot(QPointF px, const ViewInfo& view);
    void placeSnappedDot(QPointF px, const ViewInfo& view);
    void fillAt(QPointF px, const ViewInfo& view);
    void deleteAt(QPointF px, const ViewInfo& view);
    void relaxStep(QPointF px, const ViewInfo& view);
    /** Where a relax pass takes a border point distance px from the brush centre: along the border, corners staying put. */
    glm::dvec3 relaxedBorderPoint(geo::Index p, double distance) const;
    void loopPreview(geo::Index edge, double fraction, std::vector<std::pair<glm::dvec3, glm::dvec3>>& out) const;
    double edgeFraction(geo::Index edge, QPointF px, const ViewInfo& view) const;
    /** Starts moving the edge (its whole loop with loop) or else the face under h; false with neither. */
    bool beginMove(const Hover& h, bool loop, QPointF px, const ViewInfo& view);
    void updateMove(QPointF px, const ViewInfo& view);
    /** Where the cursor's ray meets the view-facing plane through at. */
    static glm::dvec3 viewPlaneHit(QPointF px, const ViewInfo& view, const glm::dvec3& at);
    void commitDrag(const ViewInfo& view);
    bool run(const char* command, const nlohmann::json& call, nlohmann::json* result = nullptr);
    /** Adds the retopo mesh, the reference to connect, and create=True. */
    nlohmann::json targetCall(nlohmann::json flags) const;
    /** The border run Tab Shift (whole loop) or Tab Ctrl (to the extrude angle) would extrude from edge. */
    retopo::BorderRun extrudeRun(geo::Index edge, bool wholeLoop) const;
    /** Starts a run extrude from the border edge: its run, and each run point's outward direction along the surface. */
    void beginRunExtrude(geo::Index edge, bool wholeLoop);
    void updateRunExtrude(QPointF px, const ViewInfo& view);
    void drawRun(render::FrameState& s, const retopo::BorderRun& run) const;
    void removeOwnDraw(render::FrameState& s) const;
    void drawDeleteTarget(render::FrameState& s, OverlayPainter& p, const ViewInfo& view) const;

    scene::NodeId mReference = scene::kNoNode;
    std::string mRetopoName;
    scene::NodeId mRetopoId = scene::kNoNode;

    // Cached views of the scene, rebuilt when the meshes change.
    scene::MeshPtr mRefMesh;
    glm::dmat4 mRefWorld{1.0};
    geo::MeshBvh mRefBvh;
    std::vector<glm::dvec3> mRefFaceNormals; // world space, per face of the mesh mRefBvh was built from
    scene::MeshPtr mRetopo; // base mesh of the retopo node; ids are what the commands take
    glm::dmat4 mRetopoWorld{1.0};
    double mDrawOffset = 0.0; // the retopo mesh's drawOffset, cm
    std::optional<geo::SymmetrySpec> mSymmetry; // the retopo mesh's, in its object space (mRetopoWorld)
    /** world snapped onto the symmetry plane (or radial axis or mirror plane) when within tolerance of it, world units. */
    std::optional<glm::dvec3> symmetrySnap(const glm::dvec3& world, double tolerance) const;
    /** Where a point this close to the symmetry plane meets its mirror image: on the plane and the reference. */
    std::optional<glm::dvec3> mirrorMeet(const glm::dvec3& world, double tolerance) const;
    /** Where a point dragged across the mirror plane stops: on the plane and the reference, as seen in view. */
    std::optional<glm::dvec3> mirrorStop(const glm::dvec3& world, const ViewInfo& view) const;
    /** The other retopo points that are this one's mirror images. */
    std::vector<geo::Index> symmetryPartners(geo::Index point) const;
    /** How far from an image's exact place a point still counts as it, world units. */
    double partnerTolerance() const;
    /** world's images under every symmetry element but the identity. */
    std::vector<glm::dvec3> symmetryImages(const glm::dvec3& world) const;

    std::vector<glm::dvec3> mDots; // world space, read from the retopo mesh
    std::string mDotsText;
    glm::dmat4 mDotsWorld{1.0};
    std::vector<retopo::Guide> mGuides; // the Topology Pencil's, world space, shown here too
    std::string mGuidesText;
    Hover mHover;
    geo::Index mAnchorPoint = geo::kInvalid; // the vertex last hovered; Shift's line snap starts there while there are no dots
    QPointF mCursor;
    std::string mCursorView; // camera of the viewport the cursor was last in; hover previews draw only there
    Qt::KeyboardModifiers mMods;
    bool mTabDown = false;
    double mBrush = 60.0;

    Drag mDrag = Drag::None;
    QPointF mPressPx;
    geo::Index mDragPoint = geo::kInvalid;
    int mDragDot = -1;
    std::optional<glm::dvec3> mDotTo;
    geo::Index mDragEdge = geo::kInvalid;
    double mLoopFraction = 0.5;
    glm::dvec3 mDragStartHit{0.0};
    std::map<geo::Index, glm::dvec3> mMoved; // tweak, move and relax preview positions
    Hover mPressHover;                       // what a plain LMB press was over; dragging past the click distance moves it
    std::vector<geo::Index> mMovePoints;     // grabbed component's points first, so they win over mirror partners
    std::vector<geo::Index> mMoveEdges;
    bool mMoveOnSurface = true; // the press hit the reference, so the drag follows it; else the view plane
    glm::dvec3 mMoveCentre{0.0};
    std::array<glm::dvec3, 2> mExtendTo{};
    retopo::BorderRun mRun;
    std::vector<glm::dvec3> mRunOut;    // per run point: outward along the surface, scaled for even strip width
    std::vector<glm::dvec3> mRunTo;     // per run point: where its new point lands
    glm::dvec3 mRunPull{0.0};           // the grabbed edge's outward direction; the drag's distance is measured along it
    geo::Index mMergeTarget = geo::kInvalid;
    /** The Tweak drag is on the symmetry plane: the point welds with its mirror when dropped. */
    bool mPlaneSnap = false;

    std::unique_ptr<QObject> mFilter;
};

/** The running Retopo Draw tool, or null. */
/**
 * Indices of the smallest convex quad (else triangle) of the screen points nearest px that holds px, counter-clockwise on
 * screen; empty for none. Only those accept takes count, when given.
 */
LILA_UI_API std::vector<int> smallestFillAround(QPointF px, const std::vector<QPointF>& screen,
                                                const std::function<bool(const std::vector<int>&)>& accept = {});
/**
 * Whether a face through these corners would lie over the mesh's faces. points holds each corner's vertex (kInvalid for a
 * dot), poly its place on screen, projected every vertex in view.
 */
LILA_UI_API bool fillOverlaps(const geo::Mesh& m, const std::vector<std::optional<QPointF>>& projected, const std::vector<geo::Index>& points,
                              const std::vector<QPointF>& poly);
/** Whether a new face can use the vertex: it is on a border, or on no face. */
LILA_UI_API bool fillCorner(const geo::Mesh& m, geo::Index p);
LILA_UI_API RetopoDrawTool* activeRetopoDraw();

/**
 * A topology session's targets: the running tool's, else the selection's. With a snap surface set, a selected mesh that
 * isn't part of it is the retopo mesh and the snap surface its reference. Otherwise as retopo::resolveRetopoDraw.
 */
LILA_UI_API std::optional<retopo::RetopoDrawTargets> retopoSession();
/** Connects an existing retopo mesh to the reference it is about to be edited on. False when that failed. */
LILA_UI_API bool connectRetopoSession(const retopo::RetopoDrawTargets& targets);
/**
 * Makes reference the surface of the running session and restarts its tool on it. A mesh taken as the reference only
 * because it was selected alone becomes the retopo mesh.
 */
LILA_UI_API bool setSessionReference(scene::NodeId reference);
/** setSessionReference with the mesh under px, once the calling tool's handler has returned. */
LILA_UI_API bool pickSessionReference(QPointF px, const ViewInfo& view);

/** What the one-click mesh picker is waiting for. */
enum class RetopoPick
{
    None,
    Reference,
    Retopo,
};
LILA_UI_API RetopoPick activeRetopoPick();
/** The other mesh of the pair the picker is completing, kNoNode when it has none. */
LILA_UI_API scene::NodeId retopoPickPartner();

/** Registers "retopo.draw", "retopo.setReference" and the snap angle and space actions. */
LILA_UI_API void registerRetopoActions();
} // namespace lila::ui
