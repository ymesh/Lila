#pragma once

#include "core/Export.h"
#include "nedo/Network.h"

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

/**
 * A deformable object solved by NeDO: tetrahedra (stable Neo-Hookean solids) and triangles (shells: sheets, cans,
 * tarps) in one mesh, with pins, distance-field colliders, a floor and self contact. Plastic flow, tearing and
 * brittle fracture are options of the material. Soft bodies, the crush tool, Destruction's brittle mode and
 * Stagehand's sheet drape all run on it.
 */
namespace lila::nedo
{
/** Signed distance to a closed mesh on a regular grid, negative inside. */
struct LILA_SCENE_API DistanceGrid
{
    glm::vec3 origin{0.f};
    float cell = 0.f;
    glm::ivec3 dims{0};
    std::vector<float> values;

    static DistanceGrid fromTriangles(const std::vector<glm::vec3>& points, const std::vector<std::array<int, 3>>& tris,
                                      float cell, float padding);
    bool valid() const { return dims.x >= 2 && dims.y >= 2 && dims.z >= 2 && cell > 0.f; }
    /** Trilinear distance; outside the grid, the distance to it added. */
    float sample(const glm::vec3& p, glm::vec3* gradient = nullptr) const;
};

/** A collider: a distance grid placed in the world by a rigid transform that may change between steps. */
struct Collider
{
    const DistanceGrid* grid = nullptr;
    glm::mat4 worldToGrid{1.f};
};

struct Material
{
    // Solids (tets): Young's modulus in Pa, Poisson's ratio, density in kg/m^3.
    float youngs = 2e4f;
    float poisson = 0.35f;
    float density = 150.f;
    // Shells (triangles): stretch in N/m, bending in N*m, areal density in kg/m^2.
    float stretch = 2000.f;
    float bend = 2e-4f;
    float areal = 0.3f;
    float friction = 0.5f;
    /** Stiffness-proportional damping, seconds. */
    float damping = 1e-4f;
    /** Plastic flow: principal stretch beyond 1 +/- yield sets in as the new rest shape. 0 is elastic. */
    float yield = 0.f;
    /** Each unit of plastic strain raises the yield by this much (work hardening). */
    float hardening = 0.f;
    /** Shell hinges fold for good past this angle from their rest, radians. 0 is elastic. */
    float yieldAngle = 0.f;
    /** Shells tear along an edge stretched past this ratio. 0 never tears. */
    float tear = 0.f;
    /** Solids break between elements whose largest principal stretch passes this. 0 never breaks. */
    float fracture = 0.f;
};

struct Settings
{
    float dt = 1.f / 60.f;
    int substeps = 5;
    int iterations = 5;
    glm::vec3 gravity{0.f, -9.81f, 0.f};
    float floorY = -std::numeric_limits<float>::infinity();
    /** Contact distance for colliders, the floor and self contact, metres. */
    float thickness = 0.004f;
    bool selfCollision = true;
    /** Network weights; null reads the shipped ones. */
    const Network* network = nullptr;
};

struct Pin
{
    int vertex = -1;
    glm::vec3 target{0.f};
};

class LILA_SCENE_API Deformable
{
public:
    /** False, with the reason, when there are no usable weights or the mesh is empty. */
    bool reset(const std::vector<glm::vec3>& rest, const std::vector<std::array<int, 3>>& shells,
               const std::vector<std::array<int, 4>>& tets, const Material& material, const Settings& settings,
               std::string* error = nullptr);
    void setPins(std::vector<Pin> pins) { mPins = std::move(pins); }
    /**
     * Pre-fractured chunks, one id per element (shells first, then tets): elements of one chunk never tear or crack
     * apart. Empty lets any edge tear and any tet face crack.
     */
    void setFractureGroups(std::vector<int> groupPerElement) { mGroup = std::move(groupPerElement); }
    void setColliders(std::vector<Collider> colliders) { mColliders = std::move(colliders); }
    /** Moves every vertex, keeping topology; velocities stay unless zeroVelocity. */
    void setPositions(const std::vector<glm::vec3>& x, bool zeroVelocity = true);

    /** One frame of settings.dt. */
    void step();

    const std::vector<glm::vec3>& positions() const { return mX; }
    const std::vector<glm::vec3>& velocities() const { return mV; }
    /** Triangles to draw: the shells, then the tets' outer faces (and any faces fracture opened). */
    std::vector<std::array<int, 3>> surface() const;
    const std::vector<std::array<int, 4>>& tets() const { return mTets; }
    const std::vector<std::array<int, 3>>& shells() const { return mShells; }
    /** Per vertex, the vertex of the reset mesh it was split from by tearing or fracture. */
    const std::vector<int>& origin() const { return mOrigin; }
    /** Connected pieces now, by vertex. */
    std::vector<int> pieces(int* count = nullptr) const;
    /** True after the last step tore or broke something. */
    bool topologyChanged() const { return mTopologyChanged; }

    struct Stats
    {
        double residual = 0.0;
        double plasticStrain = 0.0; // summed over elements
        int penetrations = 0;       // vertices inside a collider
        int iterations = 0;
    };
    Stats measure() const;

private:
    struct Tet
    {
        glm::mat3 dmInv{1.f};
        float volume = 0.f;
        float restVolume = 0.f; // the volume it was made with; plastic flow keeps within kPlasticVolume of it
        float plastic = 0.f;
    };
    struct Shell
    {
        float b00 = 0.f, b01 = 0.f, b10 = 0.f, b11 = 0.f, area = 0.f, plastic = 0.f;
    };
    struct Hinge
    {
        int v[4] = {-1, -1, -1, -1};
        float k = 0.f, rest = 0.f, plastic = 0.f;
    };
    struct Ref
    {
        int index = 0, role = 0;
    };
    struct Contact
    {
        int v = -1, t = -1;
        float side = 1.f;
    };

    void build();
    glm::vec3 gradientAt(int i) const;
    bool colliderContact(const glm::vec3& p, float& pen, glm::vec3& n) const;
    void detect();
    void substep();
    void plasticFlow();
    bool breakApart();
    std::vector<std::array<int, 3>> boundaryFaces() const;

    Material mMat;
    Settings mSet;
    const Network* mNet = nullptr;
    float mH = 1.f / 300.f, mMu = 0.f, mLambda = 0.f;

    std::vector<glm::vec3> mRest, mX, mV, mVLast, mXStart, mY, mXDetect, mGrad, mStep;
    std::vector<float> mMass, mBound;
    std::vector<uint8_t> mHeld;
    std::vector<int> mOrigin;
    std::vector<int> mGroup;
    std::vector<std::array<int, 4>> mTets;
    std::vector<std::array<int, 3>> mShells;
    std::vector<Tet> mTetData;
    std::vector<Shell> mShellData;
    std::vector<Hinge> mHinges;
    std::vector<std::vector<Ref>> mVTets, mVShells, mVHinges;
    std::vector<std::array<int, 3>> mSurface; // collision surface
    std::vector<Contact> mContacts;
    std::vector<std::vector<int>> mAsVertex, mAsTriangle;
    std::vector<Pin> mPins;
    std::vector<Collider> mColliders;
    Graph mGraph;
    History mHistory;
    Scratch mScratch;
    float mQuery = 0.01f;
    bool mTopologyChanged = false;
};

/** A closed mesh filled with a lattice of tetrahedra (six per cube), and where each of its points sits in them. */
struct LILA_SCENE_API TetLattice
{
    std::vector<glm::vec3> points;
    std::vector<std::array<int, 4>> tets;
    /** Per input point: its tet and barycentric weights (four). */
    std::vector<int> pointTet;
    std::vector<glm::vec4> pointWeights;

    /** cell: lattice spacing in the mesh's units. Cubes inside or crossed by the surface are kept. */
    static TetLattice fill(const std::vector<glm::vec3>& points, const std::vector<std::array<int, 3>>& tris, float cell);
    /** The embedded points moved with the lattice. */
    std::vector<glm::vec3> embed(const std::vector<glm::vec3>& latticePositions) const;
};
} // namespace lila::nedo
