#include "scene/WeightProxyCage.h"

#include "core/Profile.h"
#include "geo/Bvh.h"
#include "geo/CrossSection.h"
#include "geo/Ops.h"
#include "scene/WeightProxyFill.h"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <tuple>
#include <unordered_map>

namespace lila::scene::weightproxy::cage
{
namespace
{
using geo::Index;

constexpr double kPi = 3.14159265358979323846;

struct Basis
{
    glm::dvec3 u, v;
};

Basis basisFor(const glm::dvec3& n)
{
    const glm::dvec3 a = std::abs(n.x) < 0.9 ? glm::dvec3(1, 0, 0) : glm::dvec3(0, 1, 0);
    const glm::dvec3 u = glm::normalize(glm::cross(n, a));
    return {u, glm::cross(n, u)};
}

int winding(const std::vector<glm::dvec2>& poly, const glm::dvec2& q)
{
    int w = 0;
    for (size_t i = 0; i < poly.size(); ++i)
    {
        const glm::dvec2 a = poly[i], b = poly[(i + 1) % poly.size()];
        const double side = (b.x - a.x) * (q.y - a.y) - (q.x - a.x) * (b.y - a.y);
        if (a.y <= q.y)
        {
            if (b.y > q.y && side > 0.0)
                ++w;
        }
        else if (b.y <= q.y && side < 0.0)
            --w;
    }
    return w;
}

double median(std::vector<double> v)
{
    if (v.empty())
        return 0.0;
    std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(v.size() / 2), v.end());
    return v[v.size() / 2];
}

double polylineLength(const std::vector<glm::dvec3>& p)
{
    double len = 0.0;
    for (size_t i = 1; i < p.size(); ++i)
        len += glm::length(p[i] - p[i - 1]);
    return len;
}

/** count + 1 points spread evenly along the polyline by length, its ends kept. */
std::vector<glm::dvec3> resample(const std::vector<glm::dvec3>& p, int count)
{
    std::vector<glm::dvec3> out;
    const double len = polylineLength(p);
    if (p.size() < 2 || len <= 0.0)
    {
        for (int k = 0; k <= count; ++k)
            out.push_back(p.empty() ? glm::dvec3(0.0) : p.front());
        return out;
    }
    out.push_back(p.front());
    size_t seg = 0;
    double walked = 0.0;
    for (int k = 1; k < count; ++k)
    {
        const double want = len * double(k) / double(count);
        while (seg + 1 < p.size() - 1 && walked + glm::length(p[seg + 1] - p[seg]) < want)
        {
            walked += glm::length(p[seg + 1] - p[seg]);
            ++seg;
        }
        const double l = glm::length(p[seg + 1] - p[seg]);
        out.push_back(p[seg] + (p[seg + 1] - p[seg]) * (l > 0.0 ? std::clamp((want - walked) / l, 0.0, 1.0) : 0.0));
    }
    out.push_back(p.back());
    return out;
}

/** One loop of a plane's cut: closed, unrepeated, running counterclockwise round the plane's normal. */
struct Cut
{
    std::vector<glm::dvec3> loop;
    glm::dvec3 centroid{0.0};
    double area = 0.0;
    double girth = 0.0;
};

/** The outermost loop of the cut that goes round origin. */
std::optional<Cut> cutAround(const geo::SectionMesh& sm, const glm::dvec3& o, const glm::dvec3& n)
{
    const Basis b = basisFor(n);
    std::optional<Cut> best;
    for (geo::SectionChain& c : geo::sectionChains(std::span(&sm, 1), o, n))
    {
        if (!c.closed)
            continue;
        if (c.points.size() > 3 && glm::length(c.points.front() - c.points.back()) < 1e-12)
            c.points.pop_back();
        if (c.points.size() < 3)
            continue;
        std::vector<glm::dvec2> p2;
        p2.reserve(c.points.size());
        for (const glm::dvec3& p : c.points)
            p2.push_back({glm::dot(p - o, b.u), glm::dot(p - o, b.v)});
        if (winding(p2, glm::dvec2(0.0)) == 0)
            continue;
        double a = 0.0;
        glm::dvec2 cen(0.0);
        for (size_t i = 0; i < p2.size(); ++i)
        {
            const glm::dvec2 p = p2[i], q = p2[(i + 1) % p2.size()];
            const double w = p.x * q.y - q.x * p.y;
            a += w;
            cen += (p + q) * w;
        }
        a *= 0.5;
        if (std::abs(a) < 1e-12 || (best && std::abs(a) <= best->area))
            continue;
        cen /= 6.0 * a;
        Cut cut;
        cut.loop = std::move(c.points);
        if (a < 0.0)
            std::reverse(cut.loop.begin(), cut.loop.end());
        cut.area = std::abs(a);
        cut.centroid = o + b.u * cen.x + b.v * cen.y;
        for (size_t i = 0; i < cut.loop.size(); ++i)
            cut.girth += glm::length(cut.loop[(i + 1) % cut.loop.size()] - cut.loop[i]);
        best = std::move(cut);
    }
    return best;
}

struct Seg
{
    int a = -1, b = -1;
};

/** A ring round a limb: where the plane sits along its chain, the cut, and its points once laid out. */
struct Station
{
    double s = 0.0;
    glm::dvec3 origin{0.0}, normal{0.0};
    bool joint = false;
    /** Goes from the armpit over the shoulder. */
    bool shoulder = false;
    Cut cut;
    std::vector<Index> points;
};

/** Joints joined by bones with no branch between. */
struct Chain
{
    std::vector<int> joints;
    std::vector<glm::dvec3> pos;
    std::vector<double> at;
    std::vector<int> segs;
    std::vector<Station> rings;
    int around = 0;
    double girth = 0.0;
    /** Edge length on this limb. */
    double h = 1.0;
    /** A palm or finger: cut from the skin itself. */
    bool hand = false;
    /** The first bone only joins a finger to the palm. */
    bool web = false;

    double length() const { return at.back(); }
    int boneAt(double s) const
    {
        for (size_t i = 0; i + 1 < at.size(); ++i)
            if (s <= at[i + 1])
                return int(i);
        return int(at.size()) - 2;
    }
    glm::dvec3 dir(int bone) const { return glm::normalize(pos[size_t(bone) + 1] - pos[size_t(bone)]); }
    glm::dvec3 pointAt(double s) const
    {
        const int i = boneAt(s);
        const double len = at[size_t(i) + 1] - at[size_t(i)];
        return pos[size_t(i)] + (pos[size_t(i) + 1] - pos[size_t(i)]) * ((s - at[size_t(i)]) / len);
    }
    glm::dvec3 jointNormal(int k) const
    {
        const glm::dvec3 n = dir(k - 1) + dir(k);
        return glm::length(n) > 1e-9 ? glm::normalize(n) : dir(k);
    }
};

class Builder
{
public:
    Builder(const geo::Mesh& surface, const geo::Mesh& skin, double snap, const std::vector<Joint>& joints, const Options& o)
        : mSurface(surface), mSkin(skin), mSnap(snap), mJoints(joints), mOpt(o), mSurfaceTriangles(triangles(surface)),
          mSkinTriangles(triangles(skin)), mSurfaceCuts(sheet(mSurfaceTriangles)), mSkinCuts(sheet(mSkinTriangles)),
          mSection{&mSurfaceCuts, glm::dmat4(1.0)}, mSkinSection{&mSkinCuts, glm::dmat4(1.0)}, mBvh(surface), mSkinBvh(skin)
    {
    }

    Result run()
    {
        LILA_ZONE();
        mSymmetric = mOpt.symmetry && skeletonSymmetric() && skinSymmetric();
        mHelper = helperJoints();
        layOutHands();
        keepCoveredBones();
        if (!pruneChains())
            return std::move(mRes);
        // The edge length: the girth of the median limb by length over the edges round it, so many short fingers
        // don't set the size for the whole body.
        std::vector<std::pair<double, double>> girths;
        double totalLength = 0.0;
        for (Chain& c : mChains)
        {
            std::vector<double> g;
            for (const Station& st : c.rings)
                g.push_back(st.cut.girth);
            c.girth = median(g);
            girths.push_back({c.girth, c.length()});
            totalLength += c.length();
        }
        std::sort(girths.begin(), girths.end());
        double weighted = girths.empty() ? 1.0 : girths.back().first;
        for (double run = 0.0; const auto& [girth, length] : girths)
            if ((run += length) >= 0.5 * totalLength)
            {
                weighted = girth;
                break;
            }
        const int around = std::max(4, mOpt.edgesAround + (mOpt.edgesAround & 1));
        mH = weighted / double(around);
        mRes.edgeLength = mH;
        mHKnown = true;
        for (Chain& c : mChains)
        {
            c.around = std::max(around, 2 * int(std::lround(c.girth / (2.0 * mH))));
            // Fingers get a little fewer than a limb, the palm enough to run into them.
            if (c.hand)
                c.around = isLeaf(c.joints.back()) || isLeaf(c.joints.front()) ? std::max(6, 2 * int(std::lround(0.375 * around))) : 2 * around;
            c.h = c.girth / double(c.around);
            trimThinEnds(c);
            thin(c);
        }
        planBranches();
        for (Chain& c : mChains)
        {
            c.h = c.girth / double(c.around);
            thin(c);
        }
        // Each limb's rings are its own.
        tbb::parallel_for(size_t(0), mChains.size(), [&](size_t c) {
            extendEnds(int(c));
            fillGaps(int(c));
        });
        partRings();
        pairRings();
        meetHands();
        // A branch too tight to fill gets more room.
        for (int tries = 0; !layOut(); ++tries)
            if (tries == 4 || !widen(mFailedAt))
                return std::move(mRes);
        assemble();
        return std::move(mRes);
    }

private:
    /** Lays quads over the rings and between them; false, with the joint it failed at, when a part can't be filled. */
    bool layOut()
    {
        mPts.clear();
        mFaces.clear();
        mBetween.clear();
        mRes.error.clear();
        mRes.rings = mRes.patches = 0;
        for (Chain& c : mChains)
            for (Station& st : c.rings)
                st.points.clear();
        layRings();
        for (size_t c = 0; c < mChains.size(); ++c)
        {
            tubes(int(c));
            caps(int(c));
        }
        for (size_t j = 0; j < mJoints.size(); ++j)
            if (mDegree[j] >= 3)
                branch(int(j));
        return fillGapsBetween();
    }

    /** Drops the ring nearest a branch, or an end, from its limb with most to spare. */
    bool widen(int joint)
    {
        Chain* most = nullptr;
        bool back = false;
        for (Chain& c : mChains)
            for (bool end : {false, true})
                if ((end ? c.joints.back() : c.joints.front()) == joint && c.rings.size() > 1 && (!most || c.rings.size() > most->rings.size()))
                {
                    most = &c;
                    back = end;
                }
        if (most)
            dropEnd(*most, back);
        return most != nullptr;
    }

    /** A part of the surface between rings, to fill with quads. */
    struct Between
    {
        std::vector<FillRing> rings;
        std::vector<Index> points;
        bool hand = false;
        double edge = 1.0;
        int joint = -1;
        Flow flow;
    };

    /** A branch's limbs, by chain and whether it is the chain's end that meets it, and how edges run between them. */
    struct Plan
    {
        std::vector<std::pair<size_t, bool>> ends;
        /** Limbs face each other in pairs, as spine and neck, arm and arm; otherwise the first splits into the others. */
        bool cross = false;
        Flow flow;
    };

    const geo::Mesh& mSurface;
    const geo::Mesh& mSkin;
    double mSnap = 0.0;
    std::vector<Joint> mJoints;
    std::vector<char> mHelper;
    Options mOpt;
    /** Rings are cut from the same triangles the parts between them are, so the two agree exactly. */
    Triangles mSurfaceTriangles, mSkinTriangles;
    geo::Mesh mSurfaceCuts, mSkinCuts;
    geo::SectionMesh mSection, mSkinSection;
    geo::MeshBvh mBvh, mSkinBvh;
    Result mRes;
    std::vector<Seg> mSegs;
    std::vector<char> mKept;
    std::vector<int> mDegree;
    std::vector<int> mSegChain;
    std::vector<Chain> mChains;
    double mH = 1.0;
    bool mHKnown = false;
    bool mSymmetric = false;
    mutable double mTolerance = 0.0;
    mutable int mAxis = 0;
    std::vector<glm::dvec3> mPts;
    std::vector<std::vector<Index>> mFaces;
    std::vector<Between> mBetween;
    std::map<int, Plan> mPlans;
    int mFailedAt = -1;
    /** The bones of each thumb inside the hand, from the hand to where it parts from the palm. */
    std::vector<std::pair<glm::dvec3, glm::dvec3>> mThumbs;

    /**
     * Joints riding on another bone, such as twist joints along it or correctives round a joint: the whole subtree lies
     * along a sibling's bone or close round the parent joint.
     */
    std::vector<char> helperJoints() const
    {
        const size_t n = mJoints.size();
        std::vector<std::vector<int>> children(n);
        for (size_t j = 0; j < n; ++j)
            if (const int p = effectiveParent(int(j)); p >= 0)
                children[size_t(p)].push_back(int(j));
        std::vector<double> reach(n, 0.0);
        auto subtree = [&](int root) {
            std::vector<int> out{root};
            for (size_t i = 0; i < out.size(); ++i)
                for (int c : children[size_t(out[i])])
                    out.push_back(c);
            return out;
        };
        std::vector<char> helper(n, 0);
        for (size_t p = 0; p < n; ++p)
        {
            const auto& kids = children[p];
            if (kids.size() < 2)
                continue;
            const glm::dvec3 origin = mJoints[p].pos;
            // The main child: the one whose subtree reaches farthest.
            int main = -1;
            double best = -1.0;
            std::vector<std::vector<int>> trees;
            for (int c : kids)
            {
                trees.push_back(subtree(c));
                double r = 0.0;
                for (int q : trees.back())
                    r = std::max(r, glm::length(mJoints[size_t(q)].pos - origin));
                if (r > best)
                {
                    best = r;
                    main = c;
                }
            }
            const glm::dvec3 d = mJoints[size_t(main)].pos - origin;
            const double len2 = glm::dot(d, d);
            if (len2 < 1e-12)
                continue;
            const double len = std::sqrt(len2);
            for (size_t k = 0; k < kids.size(); ++k)
            {
                if (kids[k] == main)
                    continue;
                const bool along = std::all_of(trees[k].begin(), trees[k].end(), [&](int q) {
                    const glm::dvec3 v = mJoints[size_t(q)].pos - origin;
                    const double t = glm::dot(v, d) / len2;
                    return t > -0.05 && t < 1.05 && glm::length(v - d * t) < 0.25 * len;
                });
                // A lone joint beside a limb (a scapula or wrist helper) is a helper too.
                const bool lone = trees[k].size() == 1 && trees[size_t(std::find(kids.begin(), kids.end(), main) - kids.begin())].size() > 1;
                if (along || lone)
                    for (int q : trees[k])
                        helper[size_t(q)] = 1;
            }
        }
        return helper;
    }

    /** The parent, past any that sit on the joint itself (a corrective root at the thigh joint). */
    int effectiveParent(int j) const
    {
        int p = mJoints[size_t(j)].parent;
        while (p >= 0 && mJoints[size_t(p)].parent >= 0 && glm::length(mJoints[size_t(p)].pos - mJoints[size_t(mJoints[size_t(p)].parent)].pos) < 1e-3)
            p = mJoints[size_t(p)].parent;
        return p;
    }

    /** Bones the surface wraps: those some of it lies nearest to. A finger bone outside a torso mesh has none. */
    void keepCoveredBones()
    {
        const std::vector<char>& helper = mHelper;
        for (size_t j = 0; j < mJoints.size(); ++j)
        {
            if (helper[j])
                continue;
            int p = effectiveParent(int(j));
            while (p >= 0 && helper[size_t(p)])
                p = effectiveParent(p);
            if (p >= 0 && glm::length(mJoints[j].pos - mJoints[size_t(p)].pos) > 1e-6)
                mSegs.push_back({p, int(j)});
        }
        std::vector<int> nearest(mSurface.pointCapacity(), -1);
        tbb::parallel_for(Index(0), mSurface.pointCapacity(), [&](Index v) {
            if (mSurface.pointValid(v))
                nearest[v] = nearestSeg(mSurface.position(v));
        });
        std::vector<size_t> count(mSegs.size(), 0);
        size_t total = 0;
        for (int k : nearest)
            if (k >= 0)
            {
                ++count[size_t(k)];
                ++total;
            }
        // What a bone and everything below it wraps: a short bone (a clavicle) counts for the arm after it.
        std::vector<size_t> below(count);
        for (bool changed = true; changed;)
        {
            changed = false;
            for (size_t k = 0; k < mSegs.size(); ++k)
            {
                size_t sum = count[k];
                for (size_t c = 0; c < mSegs.size(); ++c)
                    if (mSegs[c].a == mSegs[k].b)
                        sum += below[c];
                if (sum != below[k])
                {
                    below[k] = sum;
                    changed = true;
                }
            }
        }
        mKept.assign(mSegs.size(), 0);
        for (size_t k = 0; k < mSegs.size(); ++k)
            // A bone the meshes don't wrap (a root on the floor between the feet) would cut through them.
            mKept[k] = mJoints[size_t(mSegs[k].b)].hand || (below[k] >= std::max<size_t>(8, total / 500) && wrapped(k));
    }

    /** A finger as the skeleton has it: the joints from the hand out, and how far from the hand it parts from the others. */
    struct Finger
    {
        std::vector<int> joints;
        std::vector<glm::dvec3> pos;
        std::vector<double> at;
        double base = 0.0;
        glm::dvec3 basePos{0.0}, baseNormal{0.0};

        glm::dvec3 pointAt(double s, glm::dvec3* dir = nullptr) const
        {
            size_t i = 0;
            while (i + 2 < at.size() && s > at[i + 1])
                ++i;
            const glm::dvec3 d = glm::normalize(pos[i + 1] - pos[i]);
            if (dir)
                *dir = d;
            return pos[i] + d * (s - at[i]);
        }
    };

    /** The skin round a finger. A loop that runs out of it is open, so it isn't the finger's alone. */
    geo::Mesh skinRound(const Finger& f) const
    {
        const double reach = 0.4 * f.at.back();
        std::vector<char> in(mSkinTriangles.points.size(), 0);
        for (size_t p = 0; p < in.size(); ++p)
            for (size_t i = 0; i + 1 < f.pos.size() && !in[p]; ++i)
            {
                const glm::dvec3 a = mSkinTriangles.points[p] - f.pos[i], d = f.pos[i + 1] - f.pos[i];
                const glm::dvec3 off = a - d * std::clamp(glm::dot(a, d) / glm::dot(d, d), 0.0, 1.0);
                in[p] = glm::dot(off, off) < reach * reach;
            }
        Triangles part;
        std::vector<uint32_t> map(in.size(), ~0u);
        for (const auto& t : mSkinTriangles.faces)
        {
            if (!in[t[0]] || !in[t[1]] || !in[t[2]])
                continue;
            std::array<uint32_t, 3> g{};
            for (size_t k = 0; k < 3; ++k)
            {
                if (map[t[k]] == ~0u)
                {
                    map[t[k]] = uint32_t(part.points.size());
                    part.points.push_back(mSkinTriangles.points[t[k]]);
                }
                g[k] = map[t[k]];
            }
            part.faces.push_back(g);
        }
        return sheet(part);
    }

    /** Finds where each finger parts from the rest of the hand, from its tip inward; false when it never stands alone. */
    bool findBase(Finger& f, const std::vector<Finger>& all, size_t self) const
    {
        const geo::Mesh round = skinRound(f);
        if (round.numFaces() == 0)
            return false;
        const geo::SectionMesh section{&round, glm::dmat4(1.0)};
        auto aloneAt = [&](double s, const glm::dvec3& n, double maxGirth, double* girth) {
            const glm::dvec3 o = f.pointAt(s);
            const std::optional<Cut> cut = cutAround(section, o, n);
            if (!cut || cut->girth > maxGirth || glm::length(cut->centroid - o) > 0.6 * std::sqrt(cut->area / kPi))
                return false;
            const Basis b = basisFor(n);
            std::vector<glm::dvec2> poly;
            for (const glm::dvec3& p : cut->loop)
                poly.push_back({glm::dot(p - o, b.u), glm::dot(p - o, b.v)});
            for (size_t k = 0; k < all.size(); ++k)
                for (size_t i = 0; k != self && i + 1 < all[k].pos.size(); ++i)
                {
                    const glm::dvec3 a = all[k].pos[i], e = all[k].pos[i + 1];
                    const double da = glm::dot(a - o, n), de = glm::dot(e - o, n);
                    if ((da > 0.0) == (de > 0.0))
                        continue;
                    const glm::dvec3 x = a + (e - a) * (da / (da - de)) - o;
                    if (winding(poly, {glm::dot(x, b.u), glm::dot(x, b.v)}) != 0)
                        return false;
                }
            if (girth)
                *girth = cut->girth;
            return true;
        };
        // Square to the bone, else tilted toward the next bone out: a thumb's base leaves the palm at a slant.
        glm::dvec3 plane(0.0);
        auto alone = [&](double s, double maxGirth, double* girth) {
            glm::dvec3 n, out;
            f.pointAt(s, &n);
            f.pointAt(std::min(f.at.back(), s + 0.3 * f.at.back()), &out);
            for (double tilt : {0.0, 0.5, 1.0})
            {
                plane = glm::normalize(glm::mix(n, out, tilt));
                if (aloneAt(s, plane, maxGirth, girth))
                    return true;
                if (glm::dot(n, out) > 0.999)
                    break;
            }
            return false;
        };
        const double len = f.at.back();
        double girth = 0.0, from = -1.0;
        for (double t = 0.95; t > 0.4 && from < 0.0; t -= 0.05)
            if (alone(t * len, 1e300, &girth))
                from = t * len;
        if (from < 0.0)
            return false;
        double last = from;
        f.baseNormal = plane;
        for (double s = from; s > 0.05 * len; s -= 0.01 * len)
            if (double g = 0.0; alone(s, 1.6 * girth, &g))
            {
                last = s;
                f.baseNormal = plane;
                // A finger thickens toward its base, so what counts as still a finger follows it.
                girth = std::max(girth, std::min(g, 1.05 * girth));
            }
            else if (last - s > 0.06 * len)
                break;
        f.base = last;
        f.basePos = f.pointAt(f.base);
        return true;
    }

    /**
     * Lays a hand out as it is built by hand: wrist, a palm that carries the side-by-side fingers as one tube with a ring at
     * the knuckles, each finger from where it parts from the others, and a thumb leaving the palm's side. Joints inside the
     * palm go, since no ring can go round one of them alone. Toes come out the same way.
     */
    void layOutHands()
    {
        const size_t original = mJoints.size();
        std::vector<std::vector<int>> children(original);
        for (size_t j = 0; j < original; ++j)
        {
            if (mHelper[j])
                continue;
            int p = effectiveParent(int(j));
            while (p >= 0 && mHelper[size_t(p)])
                p = effectiveParent(p);
            if (p >= 0)
                children[size_t(p)].push_back(int(j));
        }
        for (size_t hand = 0; hand < original; ++hand)
        {
            std::vector<Finger> fingers;
            for (int c : children[hand])
            {
                Finger f;
                f.joints = {int(hand)};
                int at = c;
                for (;; at = children[size_t(at)][0])
                {
                    if (glm::length(mJoints[size_t(at)].pos - mJoints[size_t(f.joints.back())].pos) > 1e-6)
                        f.joints.push_back(at);
                    if (children[size_t(at)].size() != 1)
                        break;
                }
                if (!children[size_t(at)].empty() || f.joints.size() < 3)
                    continue;
                for (int j : f.joints)
                {
                    f.at.push_back(f.pos.empty() ? 0.0 : f.at.back() + glm::length(mJoints[size_t(j)].pos - f.pos.back()));
                    f.pos.push_back(mJoints[size_t(j)].pos);
                }
                fingers.push_back(std::move(f));
            }
            // Fingers point much the same way; a spine and two legs, or a neck and two arms, don't.
            glm::dvec3 heading(0.0);
            for (const Finger& f : fingers)
                heading += glm::normalize(f.pos.back() - f.pos.front()) / double(fingers.size());
            if (fingers.size() < 3 || glm::length(heading) < 0.6)
                continue;
            std::vector<Finger> found;
            std::vector<std::string> lost;
            std::vector<char> alone(fingers.size(), 0);
            const std::vector<Finger> laid = fingers;
            tbb::parallel_for(size_t(0), fingers.size(), [&](size_t i) { alone[i] = findBase(fingers[i], laid, i); });
            for (size_t i = 0; i < fingers.size(); ++i)
                if (alone[i])
                    found.push_back(fingers[i]);
                else
                    lost.push_back(mJoints[size_t(fingers[i].joints[1])].name);
            if (found.size() < 3)
                continue;
            for (const std::string& name : lost)
                mRes.notes.push_back("the finger at " + name + " never stands apart from the hand, so it has no loops of its own");

            // The fingers side by side leave the palm's end; one that parts much sooner (a thumb) leaves its side.
            const glm::dvec3 o = mJoints[hand].pos;
            glm::dvec3 axis(0.0);
            for (const Finger& f : found)
                axis += f.basePos - o;
            std::vector<size_t> row, side;
            for (int pass = 0; pass < 2; ++pass)
            {
                axis = glm::normalize(axis);
                std::vector<double> reach;
                for (const Finger& f : found)
                    reach.push_back(glm::dot(f.basePos - o, axis));
                const double usual = median(reach);
                row.clear();
                side.clear();
                for (size_t i = 0; i < found.size(); ++i)
                    (reach[i] < 0.7 * usual ? side : row).push_back(i);
                axis = glm::dvec3(0.0);
                for (size_t i : row)
                    axis += found[i].basePos - o;
            }
            axis = glm::normalize(axis);
            if (row.size() < 2)
                continue;

            glm::dvec3 ends(0.0);
            double spacing = 1e300;
            for (size_t i : row)
            {
                ends += found[i].basePos / double(row.size());
                for (size_t k : row)
                    if (k != i)
                        spacing = std::min(spacing, glm::length(found[i].basePos - found[k].basePos));
            }
            const glm::dvec3 palmEnd = ends - axis * (0.5 * spacing);
            // The knuckles: each finger's last joint still inside the palm.
            glm::dvec3 knuckles(0.0);
            int inside = 0;
            for (size_t i : row)
                for (size_t k = found[i].at.size(); k-- > 1;)
                    if (found[i].at[k] < found[i].base)
                    {
                        knuckles += found[i].pos[k];
                        ++inside;
                        break;
                    }
            if (inside)
                knuckles /= double(inside);

            const std::string name = mJoints[hand].name;
            auto add = [&](const glm::dvec3& p, int parent, const std::string& n, bool web) {
                mJoints.push_back({p, parent, n, true, web});
                mHelper.push_back(0);
                return int(mJoints.size()) - 1;
            };
            for (const Finger& f : fingers)
                for (size_t k = 1; k < f.joints.size(); ++k)
                    mHelper[size_t(f.joints[k])] = 1;
            const double reach = glm::dot(palmEnd - o, axis);
            int at = int(hand);
            double thumbAt = 0.0;
            if (!side.empty())
            {
                for (size_t i : side)
                    thumbAt += glm::dot(found[i].pos[1] - o, axis) / double(side.size());
                thumbAt = std::clamp(thumbAt, 0.25 * reach, 0.5 * reach);
                at = add(glm::mix(o, palmEnd, thumbAt / reach), at, name + " palm", false);
            }
            const int thumbJoint = at;
            if (const double k = glm::dot(knuckles - o, axis); inside && k > thumbAt + 0.15 * reach && k < 0.92 * reach)
                at = add(knuckles, at, name + " knuckles", false);
            const int endJoint = add(palmEnd, at, name + " fingers", false);
            auto finger = [&](const Finger& f, int parent) {
                int last = add(f.basePos, parent, mJoints[size_t(f.joints[1])].name + " base", true);
                mJoints.back().ringNormal = f.baseNormal;
                for (size_t k = 1; k < f.joints.size(); ++k)
                    if (f.at[k] > f.base + 0.04 * f.at.back())
                    {
                        // The joint itself, back in the skeleton under the finger's base.
                        mHelper[size_t(f.joints[k])] = 0;
                        mJoints[size_t(f.joints[k])].parent = last;
                        mJoints[size_t(f.joints[k])].hand = true;
                        last = f.joints[k];
                    }
            };
            for (size_t i : row)
                finger(found[i], endJoint);
            for (size_t i : side)
            {
                finger(found[i], thumbJoint);
                for (size_t k = 1; k < found[i].pos.size(); ++k)
                    mThumbs.push_back({found[i].pos[k - 1], found[i].pos[k]});
            }
            ++mRes.hands;
        }
    }

    /** Whether a cut square to the bone at its middle goes round it: true of a garment's sleeve as of a solid arm. */
    bool wrapped(size_t k) const
    {
        const glm::dvec3 a = mJoints[size_t(mSegs[k].a)].pos, b = mJoints[size_t(mSegs[k].b)].pos;
        return cutAround(mSection, 0.5 * (a + b), glm::normalize(b - a)).has_value();
    }

    int nearestSeg(const glm::dvec3& p) const
    {
        int out = -1;
        double best = 1e300;
        for (size_t k = 0; k < mSegs.size(); ++k)
        {
            const glm::dvec3 a = mJoints[size_t(mSegs[k].a)].pos, d = mJoints[size_t(mSegs[k].b)].pos - a;
            const double t = std::clamp(glm::dot(p - a, d) / glm::dot(d, d), 0.0, 1.0);
            if (const double dist = glm::length(p - (a + d * t)); dist < best)
            {
                best = dist;
                out = int(k);
            }
        }
        return out;
    }

    void buildChains()
    {
        mDegree.assign(mJoints.size(), 0);
        for (size_t k = 0; k < mSegs.size(); ++k)
            if (mKept[k])
            {
                ++mDegree[size_t(mSegs[k].a)];
                ++mDegree[size_t(mSegs[k].b)];
            }
        std::vector<std::vector<int>> segsAt(mJoints.size());
        for (size_t k = 0; k < mSegs.size(); ++k)
            if (mKept[k])
            {
                segsAt[size_t(mSegs[k].a)].push_back(int(k));
                segsAt[size_t(mSegs[k].b)].push_back(int(k));
            }
        mChains.clear();
        mSegChain.assign(mSegs.size(), -1);
        for (size_t j = 0; j < mJoints.size(); ++j)
        {
            if (mDegree[j] == 0 || mDegree[j] == 2)
                continue;
            for (int start : segsAt[j])
            {
                if (mSegChain[size_t(start)] >= 0)
                    continue;
                Chain c;
                c.joints.push_back(int(j));
                int at = int(j), seg = start;
                for (;;)
                {
                    mSegChain[size_t(seg)] = int(mChains.size());
                    c.segs.push_back(seg);
                    at = mSegs[size_t(seg)].a == at ? mSegs[size_t(seg)].b : mSegs[size_t(seg)].a;
                    c.joints.push_back(at);
                    if (mDegree[size_t(at)] != 2)
                        break;
                    seg = segsAt[size_t(at)][0] == seg ? segsAt[size_t(at)][1] : segsAt[size_t(at)][0];
                }
                // A finger is walked from the palm out, the web bone first.
                if (mJoints[size_t(c.joints.back())].web || (c.joints.size() > 2 && mJoints[size_t(c.joints[c.joints.size() - 2])].web))
                {
                    std::reverse(c.joints.begin(), c.joints.end());
                    std::reverse(c.segs.begin(), c.segs.end());
                }
                for (int jj : c.joints)
                    c.pos.push_back(mJoints[size_t(jj)].pos);
                c.hand = std::any_of(c.segs.begin(), c.segs.end(), [&](int k) { return mJoints[size_t(mSegs[size_t(k)].b)].hand; }) &&
                         !std::any_of(c.joints.begin(), c.joints.end(), [&](int jj) { return !mJoints[size_t(jj)].hand && mDegree[size_t(jj)] == 2; });
                c.web = mJoints[size_t(c.joints[1])].web;
                c.at.push_back(0.0);
                for (size_t i = 1; i < c.pos.size(); ++i)
                    c.at.push_back(c.at.back() + glm::length(c.pos[i] - c.pos[i - 1]));
                mChains.push_back(std::move(c));
            }
        }
    }

    /** Whether a ring at this plane goes round the chain's own limb only and keeps its order along the chain. */
    /** The part of a hand between its own joint and the thumb. */
    bool atWrist(const Chain& c) const
    {
        return std::any_of(c.joints.begin(), c.joints.end(), [&](int j) { return !mJoints[size_t(j)].hand; });
    }

    bool fits(int ci, Station& st, const Station* prev, const Station* next, double minGirth = 0.0, bool recenter = false) const
    {
        const geo::SectionMesh& sm = mChains[size_t(ci)].hand ? mSkinSection : mSection;
        // Off any row of vertices lying exactly on the plane, which roundoff would put on either side of it.
        st.origin += st.normal * 1.37e-4 * mSnap;
        std::optional<Cut> cut = cutAround(sm, st.origin, st.normal);
        if (!cut || cut->girth < minGirth)
            return false;
        double r = std::sqrt(cut->area / kPi);
        // Past a leaf joint the bone's line can run off centre (along one finger of a mitten): the ring follows the limb.
        if (recenter && glm::length(cut->centroid - st.origin) > 0.25 * r)
        {
            st.origin = cut->centroid;
            cut = cutAround(sm, st.origin, st.normal);
            if (!cut || cut->girth < minGirth)
                return false;
            r = std::sqrt(cut->area / kPi);
        }
        // The bone runs through the middle of the loop, not past its side.
        if (glm::length(cut->centroid - st.origin) > 0.5 * r)
            return false;
        const Basis b = basisFor(st.normal);
        std::vector<glm::dvec2> poly;
        for (const glm::dvec3& p : cut->loop)
            poly.push_back({glm::dot(p - st.origin, b.u), glm::dot(p - st.origin, b.v)});
        auto through = [&](const glm::dvec3& a, const glm::dvec3& e) {
            const double da = glm::dot(a - st.origin, st.normal), de = glm::dot(e - st.origin, st.normal);
            if ((da > 0.0) == (de > 0.0) || std::abs(da - de) < 1e-12)
                return false;
            const glm::dvec3 x = a + (e - a) * (da / (da - de));
            return winding(poly, {glm::dot(x - st.origin, b.u), glm::dot(x - st.origin, b.v)}) != 0;
        };
        // No other limb's bone passes through it, as both legs do through a loop round the hips.
        for (size_t k = 0; k < mSegs.size(); ++k)
            if (mKept[k] && mSegChain[k] != ci && !mJoints[size_t(mSegs[k].b)].web &&
                through(mJoints[size_t(mSegs[k].a)].pos, mJoints[size_t(mSegs[k].b)].pos))
                return false;
        // Nor the thumb while it is still part of the hand, for the palm's rings past it.
        if (mChains[size_t(ci)].hand && !mChains[size_t(ci)].web && !atWrist(mChains[size_t(ci)]))
            for (const auto& [a, e] : mThumbs)
                if (through(a, e))
                    return false;
        const double tol = 0.02 * r;
        auto ahead = [&](const Station& from, const std::vector<glm::dvec3>& pts, double sign) {
            return std::all_of(pts.begin(), pts.end(), [&](const glm::dvec3& p) { return sign * glm::dot(from.normal, p - from.origin) > -tol; });
        };
        if (prev && (!ahead(*prev, cut->loop, 1.0) || !ahead(st, prev->cut.loop, -1.0)))
            return false;
        if (next && (!ahead(*next, cut->loop, -1.0) || !ahead(st, next->cut.loop, 1.0)))
            return false;
        st.cut = std::move(*cut);
        return true;
    }

    /** Neighbours of s among the chain's rings. */
    std::pair<const Station*, const Station*> neighbours(const Chain& c, double s) const
    {
        const Station* prev = nullptr;
        const Station* next = nullptr;
        for (const Station& st : c.rings)
            if (st.s < s)
                prev = &st;
            else if (!next)
                next = &st;
        return {prev, next};
    }

    /**
     * Whether a plane lies across a limb's first bone out of a branch where that bone turns sharply into the limb (hips
     * to thigh): a ring there slices the hips side on.
     */
    bool sideways(const Chain& c, double s, const glm::dvec3& normal) const
    {
        const size_t bones = c.pos.size() - 1;
        if (bones < 2)
            return false;
        const double turn = 0.64; // about 50 degrees
        // Square to the limb itself or nearly: a ring on the joint's bisector still slices the hips at an angle.
        const double square = 0.95;
        if (mDegree[size_t(c.joints.front())] >= 3 && s <= c.at[1] + 1e-9 && glm::dot(c.dir(0), c.dir(1)) < turn)
            return glm::dot(normal, c.dir(1)) < square;
        const int last = int(bones) - 1;
        if (mDegree[size_t(c.joints.back())] >= 3 && s >= c.at[bones - 1] - 1e-9 && glm::dot(c.dir(last), c.dir(last - 1)) < turn)
            return glm::dot(normal, c.dir(last - 1)) < square;
        return false;
    }

    bool tryAdd(int ci, double s, const glm::dvec3& normal, bool recenter = false)
    {
        Chain& c = mChains[size_t(ci)];
        // Rings closer than about half an edge to one already placed add nothing; earlier ones (joints) win.
        const double near = mHKnown ? 0.5 * c.h : 1e-6;
        for (const Station& st : c.rings)
            if (std::abs(st.s - s) < near)
                return false;
        if (c.web ? s < c.at[1] - 1e-9 : sideways(c, s, normal))
            return false;
        Station st;
        st.s = s;
        st.origin = c.pointAt(s);
        st.normal = normal;
        auto [prev, next] = neighbours(c, s);
        if (!fits(ci, st, prev, next, 0.0, recenter))
            return false;
        if (mHKnown && ((prev && crowded(c, *prev, st)) || (next && crowded(c, st, *next))))
            return false;
        c.rings.insert(std::upper_bound(c.rings.begin(), c.rings.end(), s, [](double v, const Station& x) { return v < x.s; }), std::move(st));
        return true;
    }

    bool isLeaf(int joint) const { return mDegree[size_t(joint)] == 1; }

    /** A ring at each joint, then between joints; a leaf joint gets one square to its bone. */
    void baseRings(int ci, int between)
    {
        Chain& c = mChains[size_t(ci)];
        c.rings.clear();
        const int m = int(c.pos.size()) - 1;
        for (int k = 1; k < m; ++k)
        {
            // On the bisector; where that cuts into a neighbour, square to the bone after or before.
            const glm::dvec3 own = mJoints[size_t(c.joints[size_t(k)])].ringNormal;
            const glm::dvec3 first = glm::length(own) > 0.5 ? own : c.jointNormal(k);
            if (tryAdd(ci, c.at[size_t(k)], first) || (c.hand && (tryAdd(ci, c.at[size_t(k)], c.dir(k)) || (!(c.web && k == 1) && tryAdd(ci, c.at[size_t(k)], c.dir(k - 1))))))
                for (Station& st : c.rings)
                    st.joint = st.joint || st.s == c.at[size_t(k)];
        }
        // A palm is short: anywhere along it that stands clear of the thumb will do, nearest the fingers first.
        if (c.hand && !c.web)
            for (double t = 0.95; t > 0.05 && c.rings.empty(); t -= 0.05)
                if (!tryAdd(ci, t * c.length(), c.dir(c.boneAt(t * c.length()))))
                    tryAdd(ci, t * c.length(), glm::normalize(c.pos.back() - c.pos.front()));
        if (isLeaf(c.joints.back()))
            tryAdd(ci, c.length(), c.dir(m - 1));
        if (isLeaf(c.joints.front()))
            tryAdd(ci, 0.0, c.dir(0));
        for (int i = 0; i < m; ++i)
            for (int s = 1; s <= between; ++s)
                tryAdd(ci, c.at[size_t(i)] + (c.at[size_t(i) + 1] - c.at[size_t(i)]) * double(s) / double(between + 1), c.dir(i));
    }

    /** Rings that nearly coincide: of each pair the joint ring stays. Requested rings closer than an edge stay; they were asked for. */
    void thin(Chain& c) const
    {
        for (size_t i = 1; i < c.rings.size();)
        {
            if (!crowded(c, c.rings[i - 1], c.rings[i]))
            {
                ++i;
                continue;
            }
            const bool first = c.rings[i].joint != c.rings[i - 1].joint ? c.rings[i].joint : i == 1 && !isLeaf(c.joints.front());
            c.rings.erase(c.rings.begin() + std::ptrdiff_t(first ? i - 1 : i));
        }
    }

    /** Rings that would read as one doubled line. A finger keeps its joints' rings however short its bones. */
    static bool crowded(const Chain& c, const Station& a, const Station& b)
    {
        double least = 1e300;
        for (const glm::dvec3& p : b.cut.loop)
            least = std::min(least, glm::dot(p - a.origin, a.normal));
        return glm::length(a.cut.centroid - b.cut.centroid) < (c.hand ? 0.2 : 0.5) * c.h || least < (c.hand ? 0.0 : 0.25) * c.h;
    }

    /** Rings at a leaf end too thin for the chain's edges (fingers past a hand) go; the end is capped before them. */
    void trimThinEnds(Chain& c) const
    {
        const double min = 0.4 * double(c.around) * c.h;
        if (isLeaf(c.joints.back()))
            while (c.rings.size() > 1 && c.rings.back().cut.girth < min)
                c.rings.pop_back();
        if (isLeaf(c.joints.front()))
            while (c.rings.size() > 1 && c.rings.front().cut.girth < min)
                c.rings.erase(c.rings.begin());
    }

    /** A limb ending free that is shorter than it is thick: a clavicle left after the arm mesh was left out. */
    bool stub(const Chain& c) const
    {
        if (!isLeaf(c.joints.front()) && !isLeaf(c.joints.back()))
            return false;
        if (isLeaf(c.joints.front()) && isLeaf(c.joints.back()))
            return false;
        std::vector<double> g;
        for (const Station& st : c.rings)
            g.push_back(st.cut.girth);
        return !c.hand && c.length() < 1.5 * median(g) / (2.0 * kPi);
    }

    /** Drops limbs no ring fits round (an arm socket on a torso mesh) and stubs, until every chain is a limb. */
    bool pruneChains()
    {
        for (;;)
        {
            buildChains();
            if (mChains.empty())
            {
                mRes.error = "the joints don't run through the meshes";
                return false;
            }
            bool pruned = false;
            tbb::parallel_for(size_t(0), mChains.size(), [&](size_t c) { baseRings(int(c), std::max(1, mOpt.loopsPerBone)); });
            for (size_t c = 0; c < mChains.size(); ++c)
            {
                if (!mChains[c].rings.empty() && !stub(mChains[c]))
                    continue;
                for (int k : mChains[c].segs)
                    mKept[size_t(k)] = 0;
                pruned = true;
            }
            if (!pruned)
                break;
        }
        if (mOpt.loopsPerBone < 1)
            for (size_t c = 0; c < mChains.size(); ++c)
            {
                std::vector<Station> keep = std::move(mChains[c].rings);
                baseRings(int(c), 0);
                if (mChains[c].rings.empty())
                    mChains[c].rings = std::move(keep);
            }
        return true;
    }

    /**
     * The farthest s from `from` toward `to` where a ring still fits, stepping and then narrowing in. Planes past the
     * chain's ends carry on along its end bones.
     */
    double march(int ci, const Station& from, double to, double minGirth, bool recenter)
    {
        const Chain& c = mChains[size_t(ci)];
        const double sign = to > from.s ? 1.0 : -1.0;
        const double step = 0.5 * c.h;
        auto fitsAt = [&](double s) {
            Station st;
            st.s = s;
            st.origin = c.pointAt(s);
            st.normal = c.dir(c.boneAt(std::clamp(s, 0.0, c.length())));
            return fits(ci, st, sign > 0 ? &from : nullptr, sign > 0 ? nullptr : &from, minGirth, recenter);
        };
        double good = from.s;
        for (double s = from.s + sign * step; sign * (to - s) >= 0.0; s += sign * step)
        {
            if (fitsAt(s))
            {
                good = s;
                continue;
            }
            double bad = s;
            for (int i = 0; i < 4; ++i)
            {
                const double mid = 0.5 * (good + bad);
                (fitsAt(mid) ? good : bad) = mid;
            }
            break;
        }
        return good;
    }

    /**
     * A ring from the armpit over the shoulder where an arm leaves the body, its plane turned toward the body's own axis: as
     * near the body as one goes round the arm alone.
     */
    bool addShoulder(int ci, bool atEnd)
    {
        Chain& c = mChains[size_t(ci)];
        const int joint = atEnd ? c.joints.back() : c.joints.front();
        const auto plan = mPlans.find(joint);
        if (c.hand || mJoints[size_t(joint)].hand || plan == mPlans.end() || plan->second.ends[0].first == size_t(ci))
            return false;
        const Chain& trunk = mChains[plan->second.ends[0].first];
        const glm::dvec3 axis = (plan->second.ends[0].second ? trunk.rings.back() : trunk.rings.front()).normal;
        const Station from = atEnd ? c.rings.back() : c.rings.front();
        const glm::dvec3 out = from.normal - axis * glm::dot(from.normal, axis);
        if (glm::length(out) < 0.5 || std::abs(glm::dot(glm::normalize(c.pos.back() - c.pos.front()), axis)) > 0.85)
            return false;
        const double near = atEnd ? c.length() : 0.0;
        for (int step = 1; step < 40; ++step)
            for (double turn : {1.0, 0.75, 0.5, 0.25})
            {
                Station st;
                st.shoulder = true;
                st.s = near + (from.s - near) * double(step) / 40.0;
                st.origin = c.pointAt(st.s);
                st.normal = glm::normalize(glm::mix(from.normal, glm::normalize(out), turn));
                if (!fits(ci, st, atEnd ? &from : nullptr, atEnd ? nullptr : &from, 0.0, true) || st.cut.girth > 1.8 * c.girth ||
                    glm::length(st.cut.centroid - from.cut.centroid) < 0.5 * c.h)
                    continue;
                c.rings.insert(atEnd ? c.rings.end() : c.rings.begin(), std::move(st));
                return true;
            }
        return false;
    }

    /** Rings out to where a limb meets a branch, and on past a leaf joint while the limb stays thick enough to ring. */
    void extendEnds(int ci)
    {
        for (int end = 0; end < 2; ++end)
        {
            Chain& c = mChains[size_t(ci)];
            if (c.rings.empty())
                return;
            const bool atEnd = end == 1;
            const Station from = atEnd ? c.rings.back() : c.rings.front();
            const double sign = atEnd ? 1.0 : -1.0;
            const int joint = atEnd ? c.joints.back() : c.joints.front();
            if (isLeaf(joint))
            {
                const double to = atEnd ? c.length() + c.girth : -c.girth;
                const double s = march(ci, from, to, (c.hand ? 0.6 : 0.4) * c.girth, true);
                if (sign * (s - from.s) > 0.25 * c.h)
                    tryAdd(ci, s, c.dir(atEnd ? int(c.pos.size()) - 2 : 0), true);
            }
            // A palm stops short of its fingers, leaving room for its edges to run into theirs.
            else if (!addShoulder(ci, atEnd) && !(c.web && !atEnd) && !(c.hand && !c.web && atEnd && !atWrist(c)))
            {
                // Short of the last fitting plane, so the ring doesn't graze the limb beside it.
                const double s = march(ci, from, atEnd ? c.length() : 0.0, 0.0, false) - sign * 0.25 * c.h;
                if (sign * (s - from.s) > 0.25 * c.h)
                    tryAdd(ci, s, c.dir(c.boneAt(s)));
            }
        }
    }

    /** More rings where neighbours lie farther apart than maxAspect faces' width. */
    void fillGaps(int ci)
    {
        Chain& c = mChains[size_t(ci)];
        const double limit = std::max(0.25, mOpt.maxAspect) * c.h;
        struct Want
        {
            double s;
            glm::dvec3 n;
        };
        std::vector<Want> wants;
        for (size_t i = 0; i + 1 < c.rings.size(); ++i)
        {
            const Station& a = c.rings[i];
            const Station& b = c.rings[i + 1];
            const double gap = glm::length(a.cut.centroid - b.cut.centroid);
            const int extra = int(std::ceil(gap / limit)) - 1;
            for (int k = 1; k <= extra; ++k)
            {
                const double t = double(k) / double(extra + 1);
                const glm::dvec3 n = a.normal * (1.0 - t) + b.normal * t;
                wants.push_back({a.s + (b.s - a.s) * t, glm::length(n) > 1e-9 ? glm::normalize(n) : a.normal});
            }
        }
        for (const Want& w : wants)
            tryAdd(ci, w.s, w.n);
        // And where the limb swells or narrows between two rings (a skull, a calf), which flat faces would cut through.
        for (int pass = 0; pass < 2; ++pass)
        {
            wants.clear();
            for (size_t i = 0; i + 1 < c.rings.size(); ++i)
            {
                const Station& a = c.rings[i];
                const Station& b = c.rings[i + 1];
                if (b.s - a.s < 1.5 * c.h)
                    continue;
                Station mid;
                mid.s = 0.5 * (a.s + b.s);
                mid.origin = 0.5 * (a.cut.centroid + b.cut.centroid);
                mid.normal = glm::normalize(a.normal + b.normal);
                const std::optional<Cut> cut = cutAround(c.hand ? mSkinSection : mSection, mid.origin, mid.normal);
                if (!cut)
                    continue;
                const double r = std::sqrt(cut->area / kPi), flat = 0.5 * (std::sqrt(a.cut.area / kPi) + std::sqrt(b.cut.area / kPi));
                if (std::abs(r - flat) > 0.08 * r || glm::length(cut->centroid - mid.origin) > 0.12 * r)
                    wants.push_back({mid.s, mid.normal});
            }
            for (const Want& w : wants)
                tryAdd(ci, w.s, w.n, w.s > c.length() || w.s < 0.0);
        }
    }

    static void dropEnd(Chain& c, bool back) { c.rings.erase(back ? c.rings.end() - 1 : c.rings.begin()); }

    /** Moves a limb's only ring a step away from the branch; false once there is nowhere left for it. */
    bool slideOut(Chain* c, bool back) const
    {
        const double step = (back ? -0.05 : 0.05) * c->length();
        for (double s = c->rings[0].s + step; s > 0.0 && s < c->length(); s += step)
        {
            Station st;
            st.s = s;
            st.origin = c->pointAt(s);
            st.normal = c->dir(c->boneAt(s));
            if (!fits(int(c - mChains.data()), st, nullptr, nullptr))
                continue;
            c->rings[0] = std::move(st);
            return true;
        }
        return false;
    }

    /** Whether ring a passes through the area ring b goes round, or within touching of its edge. */
    static bool runsThrough(const Station& a, const Station& b, double touching)
    {
        const Basis f = basisFor(b.normal);
        std::vector<glm::dvec2> poly;
        for (const glm::dvec3& p : b.cut.loop)
            poly.push_back({glm::dot(p - b.origin, f.u), glm::dot(p - b.origin, f.v)});
        for (size_t i = 0; i < a.cut.loop.size(); ++i)
        {
            const glm::dvec3 p = a.cut.loop[i] - b.origin, q = a.cut.loop[(i + 1) % a.cut.loop.size()] - b.origin;
            const double dp = glm::dot(p, b.normal), dq = glm::dot(q, b.normal);
            if ((dp > 0.0) == (dq > 0.0))
                continue;
            const glm::dvec3 x = p + (q - p) * (dp / (dp - dq));
            const glm::dvec2 at(glm::dot(x, f.u), glm::dot(x, f.v));
            if (winding(poly, at) != 0)
                return true;
            for (size_t k = 0; touching > 0.0 && k < poly.size(); ++k)
                if (glm::length(poly[k] - at) < touching)
                    return true;
        }
        return false;
    }

    /** Which connected piece of the skin each of its triangles is in. */
    std::vector<int> skinPieces() const
    {
        std::vector<int> out(mSkinTriangles.faces.size(), -1);
        int count = 0;
        for (uint32_t t = 0; t < out.size(); ++t)
        {
            if (out[t] >= 0)
                continue;
            out[t] = count;
            for (std::vector<uint32_t> todo{t}; !todo.empty();)
            {
                const uint32_t f = todo.back();
                todo.pop_back();
                for (uint32_t o : mSkinTriangles.across[f])
                    if (o != ~0u && out[o] < 0)
                    {
                        out[o] = count;
                        todo.push_back(o);
                    }
            }
            ++count;
        }
        return out;
    }

    /** A limb that ends at a hand meets it on the hand's own skin, past the end of a sleeve or an arm that is a separate piece. */
    void meetHands()
    {
        std::vector<int> pieces;
        auto pieceAt = [&](const Cut& cut) {
            geo::BvhClosest hit;
            return mSkinBvh.closestPoint(cut.loop.front(), hit) ? pieces[hit.triangle] : -1;
        };
        for (Chain& c : mChains)
            for (bool back : {false, true})
            {
                const int joint = back ? c.joints.back() : c.joints.front();
                if (c.hand || c.rings.empty() || !mJoints[size_t(joint)].hand || mDegree[size_t(joint)] < 3)
                    continue;
                if (pieces.empty())
                    pieces = skinPieces();
                int hand = -1;
                for (const Chain& palm : mChains)
                    if (palm.hand && !palm.rings.empty() && (palm.joints.front() == joint || palm.joints.back() == joint))
                        hand = pieceAt(palm.joints.front() == joint ? palm.rings.front().cut : palm.rings.back().cut);
                Station& st = back ? c.rings.back() : c.rings.front();
                const double end = back ? c.length() : 0.0;
                for (int step = 0; step <= 20; ++step)
                {
                    Station at = st;
                    at.s = st.s + (end - st.s) * double(step) / 20.0;
                    at.origin += c.pointAt(std::clamp(at.s, 0.0, c.length())) - c.pointAt(std::clamp(st.s, 0.0, c.length()));
                    std::optional<Cut> cut = cutAround(mSkinSection, at.origin, at.normal);
                    if (!cut || pieceAt(*cut) != hand)
                        continue;
                    at.cut = std::move(*cut);
                    st = std::move(at);
                    break;
                }
            }
    }

    /** Gives limbs that mirror each other as many rings where one couldn't fit some, or the branches between them would be lopsided. */
    void pairRings()
    {
        const std::vector<size_t> mirror = mirrors();
        for (size_t a = 0; a < mChains.size(); ++a)
        {
            const size_t b = mirror[a];
            if (b <= a || mChains[a].hand || mChains[a].rings.size() == mChains[b].rings.size())
                continue;
            const bool fromA = mChains[a].rings.size() > mChains[b].rings.size();
            const Chain& from = mChains[fromA ? a : b];
            Chain& to = mChains[fromA ? b : a];
            std::vector<Station> rings;
            for (Station st : from.rings)
            {
                st.origin[mAxis] = -st.origin[mAxis];
                st.normal[mAxis] = -st.normal[mAxis];
                std::optional<Cut> cut = cutAround(mSection, st.origin, st.normal);
                if (!cut || std::abs(cut->girth - st.cut.girth) > 0.1 * st.cut.girth)
                    break;
                st.cut = std::move(*cut);
                rings.push_back(std::move(st));
            }
            if (rings.size() == from.rings.size())
                to.rings = std::move(rings);
        }
    }

    /** Where two limbs' rings cross at a branch (the sleeves of a robe, over its chest), the one nearer the branch goes. */
    void partRings()
    {
        const std::vector<size_t> mirror = mirrors();
        struct End
        {
            Chain* chain;
            bool back;
            const Station& ring() const { return back ? chain->rings.back() : chain->rings.front(); }
        };
        for (size_t j = 0; j < mJoints.size(); ++j)
        {
            if (mDegree[j] < 3)
                continue;
            std::vector<End> ends;
            for (Chain& c : mChains)
            {
                if (c.joints.front() == int(j))
                    ends.push_back({&c, false});
                if (c.joints.back() == int(j))
                    ends.push_back({&c, true});
            }
            // A ring that has spread onto the body (a neck's, out over the shoulders) isn't the limb's.
            for (End& e : ends)
                while (!e.chain->hand && e.chain->rings.size() > 1 && !e.ring().shoulder && e.ring().cut.girth > 1.5 * e.chain->girth)
                    dropEnd(*e.chain, e.back);
            for (bool moved = true; moved;)
            {
                moved = false;
                for (size_t a = 0; a < ends.size() && !moved; ++a)
                    for (size_t b = a + 1; b < ends.size() && !moved; ++b)
                    {
                        const Station &x = ends[a].ring(), &y = ends[b].ring();
                        // Mirrored limbs' rings meet right on the plane between them; fingers lie against each other without crossing.
                        const double touching = ends[a].chain->hand || ends[b].chain->hand ? 0.0 : 0.02 * std::min(x.cut.girth, y.cut.girth);
                        if (!runsThrough(x, y, touching) && !runsThrough(y, x, touching))
                            continue;
                        const double dx = glm::length(x.cut.centroid - mJoints[j].pos), dy = glm::length(y.cut.centroid - mJoints[j].pos);
                        const bool first = ends[b].chain->rings.size() < 2 || (ends[a].chain->rings.size() > 1 && dx < dy);
                        End& e = ends[first ? a : b];
                        if (e.chain->rings.size() < 2)
                        {
                            const bool slidA = slideOut(ends[a].chain, ends[a].back), slidB = slideOut(ends[b].chain, ends[b].back);
                            moved = slidA || slidB;
                            continue;
                        }
                        dropEnd(*e.chain, e.back);
                        if (Chain& twin = mChains[mirror[size_t(e.chain - mChains.data())]]; &twin != e.chain && !twin.hand && twin.rings.size() > e.chain->rings.size())
                            dropEnd(twin, e.back);
                        moved = true;
                    }
            }
        }
    }

    /** The front of a branch: across the plane its limbs spread in. */
    glm::dvec3 branchFront(int joint) const
    {
        std::vector<glm::dvec3> dirs;
        for (size_t c = 0; c < mChains.size(); ++c)
        {
            const Chain& ch = mChains[c];
            if (ch.joints.front() == joint && !ch.rings.empty())
                dirs.push_back(glm::normalize(ch.rings.front().cut.centroid - mJoints[size_t(joint)].pos));
            if (ch.joints.back() == joint && !ch.rings.empty())
                dirs.push_back(glm::normalize(ch.rings.back().cut.centroid - mJoints[size_t(joint)].pos));
        }
        glm::dvec3 f(0.0);
        for (size_t i = 0; i < dirs.size(); ++i)
            for (size_t k = i + 1; k < dirs.size(); ++k)
            {
                glm::dvec3 x = glm::cross(dirs[i], dirs[k]);
                if (glm::dot(x, f) < 0.0)
                    x = -x;
                f += x;
            }
        // On the mirror plane the front faces along it, or rings there would start off centre.
        if (glm::dvec3 g = f; mSymmetric && std::abs(mJoints[size_t(joint)].pos[mAxis]) < mTolerance)
        {
            g[mAxis] = 0.0;
            if (glm::length(g) > 0.3 * glm::length(f))
                f = g;
        }
        return glm::length(f) > 1e-9 ? glm::normalize(f) : basisFor(dirs.empty() ? glm::dvec3(0, 1, 0) : dirs[0]).u;
    }

    /** Lays each ring's points: as many round as its chain has, the first and middle ones where it crosses the branch's plane. */
    void layRings()
    {
        std::vector<glm::dvec3> front(mJoints.size(), glm::dvec3(0.0));
        for (size_t j = 0; j < mJoints.size(); ++j)
            if (mDegree[j] >= 3)
                front[j] = branchFront(int(j));
        for (Chain& c : mChains)
        {
            const int a = c.joints.front(), b = c.joints.back();
            glm::dvec3 fa = mDegree[size_t(a)] >= 3 ? front[size_t(a)] : glm::dvec3(0.0);
            glm::dvec3 fb = mDegree[size_t(b)] >= 3 ? front[size_t(b)] : glm::dvec3(0.0);
            if (glm::length(fa) == 0.0 && glm::length(fb) == 0.0)
            {
                // A limb with no branch: split across whichever axis it runs least along.
                const glm::dvec3 d = glm::abs(c.pos.back() - c.pos.front());
                fa = d.z <= d.x && d.z <= d.y ? glm::dvec3(0, 0, 1) : d.x <= d.y ? glm::dvec3(1, 0, 0) : glm::dvec3(0, 1, 0);
            }
            if (glm::length(fa) == 0.0)
                fa = fb;
            if (glm::length(fb) == 0.0)
                fb = fa;
            if (glm::dot(fa, fb) < 0.0)
                fb = -fb;
            mRes.rings += int(c.rings.size());
            for (Station& st : c.rings)
            {
                const double t = c.length() > 0.0 ? std::clamp(st.s / c.length(), 0.0, 1.0) : 0.0;
                glm::dvec3 f = fa * (1.0 - t) + fb * t;
                f -= st.normal * glm::dot(f, st.normal);
                f = glm::length(f) > 1e-9 ? glm::normalize(f) : basisFor(st.normal).u;
                for (const glm::dvec3& p : layRing(st, c.around, f))
                {
                    st.points.push_back(Index(mPts.size()));
                    mPts.push_back(p);
                }
            }
        }
    }

    static std::vector<glm::dvec3> layRing(const Station& st, int count, const glm::dvec3& f)
    {
        const std::vector<glm::dvec3>& loop = st.cut.loop;
        const size_t n = loop.size();
        const glm::dvec3 side = glm::cross(st.normal, f);
        struct Crossing
        {
            size_t edge;
            glm::dvec3 p;
            double side;
        };
        std::vector<Crossing> xs;
        for (size_t i = 0; i < n; ++i)
        {
            const glm::dvec3 a = loop[i], b = loop[(i + 1) % n];
            const double da = glm::dot(f, a - st.origin), db = glm::dot(f, b - st.origin);
            if ((da < 0.0) != (db < 0.0))
            {
                const glm::dvec3 p = a + (b - a) * (da / (da - db));
                xs.push_back({i, p, glm::dot(side, p - st.origin)});
            }
        }
        if (xs.size() < 2)
        {
            xs.clear();
            size_t hi = 0, lo = 0;
            for (size_t i = 0; i < n; ++i)
            {
                if (glm::dot(side, loop[i] - st.origin) > glm::dot(side, loop[hi] - st.origin))
                    hi = i;
                if (glm::dot(side, loop[i] - st.origin) < glm::dot(side, loop[lo] - st.origin))
                    lo = i;
            }
            xs.push_back({hi, loop[hi], 1.0});
            xs.push_back({lo, loop[lo], -1.0});
        }
        const auto [lo, hi] = std::minmax_element(xs.begin(), xs.end(), [](const Crossing& x, const Crossing& y) { return x.side < y.side; });
        auto walk = [&](const Crossing& from, const Crossing& to) {
            std::vector<glm::dvec3> path{from.p};
            for (size_t i = (from.edge + 1) % n;; i = (i + 1) % n)
            {
                path.push_back(loop[i]);
                if (i == to.edge)
                    break;
            }
            path.push_back(to.p);
            return path;
        };
        std::vector<glm::dvec3> out = resample(walk(*hi, *lo), count / 2);
        out.pop_back();
        std::vector<glm::dvec3> back = resample(walk(*lo, *hi), count / 2);
        out.insert(out.end(), back.begin(), back.end() - 1);
        return out;
    }

    void tubes(int ci)
    {
        const Chain& c = mChains[size_t(ci)];
        for (size_t i = 0; i + 1 < c.rings.size(); ++i)
        {
            const auto& a = c.rings[i].points;
            const auto& b = c.rings[i + 1].points;
            const size_t n = a.size();
            for (size_t k = 0; k < n; ++k)
                mFaces.push_back({a[k], a[(k + 1) % n], b[(k + 1) % n], b[k]});
        }
    }

    /** Takes the rings in order round where they meet, with quads of about their own size wanted between them. */
    void addBetween(const std::vector<std::pair<const Station*, bool>>& rings, bool hand, double edge, int joint, const Flow& flow = {})
    {
        Between b{{}, {}, hand, edge, joint, flow};
        for (const auto& [st, ahead] : rings)
        {
            FillRing r{st->origin, st->normal, st->cut.loop, {}, ahead};
            for (Index p : st->points)
            {
                r.points.push_back(mPts[p]);
                b.points.push_back(p);
            }
            b.rings.push_back(std::move(r));
        }
        mBetween.push_back(std::move(b));
    }

    bool fillGapsBetween()
    {
        std::vector<Fill> fills(mBetween.size());
        tbb::parallel_for(size_t(0), fills.size(), [&](size_t i) {
            const Between& b = mBetween[i];
            fills[i] = fillBetween(b.hand ? mSkinTriangles : mSurfaceTriangles, b.rings, b.edge, b.flow);
        });
        for (size_t i = 0; i < fills.size(); ++i)
        {
            if (!fills[i].error.empty())
            {
                mFailedAt = mBetween[i].joint;
                mRes.error = (mBetween[i].rings.size() > 1 ? "couldn't fill the branch at " : "couldn't fill the end at ") +
                             mJoints[size_t(mFailedAt)].name + " with quads: " + fills[i].error;
                return false;
            }
            std::vector<Index> map = mBetween[i].points;
            for (const glm::dvec3& p : fills[i].points)
            {
                map.push_back(Index(mPts.size()));
                mPts.push_back(p);
            }
            for (const auto& face : fills[i].faces)
            {
                std::vector<Index> g;
                for (uint32_t k : face)
                    g.push_back(map[k]);
                mFaces.push_back(std::move(g));
            }
            ++mRes.patches;
        }
        return true;
    }

    void caps(int ci)
    {
        const Chain& c = mChains[size_t(ci)];
        for (int end = 0; end < 2; ++end)
        {
            const int joint = end ? c.joints.back() : c.joints.front();
            if (isLeaf(joint))
                addBetween({{end ? &c.rings.back() : &c.rings.front(), end == 1}}, c.hand, c.h, joint);
        }
    }

    /** Where limbs meet: the ring nearest the branch on each, in order round the plane they spread in. */
    void branch(int joint)
    {
        std::vector<std::pair<const Station*, bool>> rings;
        std::vector<double> edge;
        const Plan& plan = mPlans.at(joint);
        for (const auto& [c, back] : plan.ends)
        {
            rings.push_back({back ? &mChains[c].rings.back() : &mChains[c].rings.front(), back});
            edge.push_back(mChains[c].h);
        }
        addBetween(rings, mJoints[size_t(joint)].hand, median(edge), joint, plan.flow);
    }

    /** The limbs at a branch in order round the plane they spread in. */
    std::vector<std::pair<size_t, bool>> limbsRound(int joint) const
    {
        const glm::dvec3 centre = mJoints[size_t(joint)].pos;
        const Basis plane = basisFor(branchFront(joint));
        std::vector<std::pair<double, std::pair<size_t, bool>>> found;
        for (size_t c = 0; c < mChains.size(); ++c)
            for (bool back : {false, true})
                if ((back ? mChains[c].joints.back() : mChains[c].joints.front()) == joint)
                {
                    const glm::dvec3 v = (back ? mChains[c].rings.back() : mChains[c].rings.front()).cut.centroid - centre;
                    found.push_back({std::atan2(glm::dot(v, plane.v), glm::dot(v, plane.u)), {c, back}});
                }
        std::sort(found.begin(), found.end());
        std::vector<std::pair<size_t, bool>> out;
        for (const auto& f : found)
            out.push_back(f.second);
        return out;
    }

    bool isPalm(const Chain& c) const { return c.hand && !c.web && !atWrist(c) && !isLeaf(c.joints.back()) && !isLeaf(c.joints.front()); }

    /** The best way for the edges to run at a branch with these counts round its limbs; the cost is high when none fits. */
    double flowFor(const Plan& plan, const std::vector<int>& around, Flow& flow) const
    {
        constexpr double kNone = 10.0;
        std::vector<int> half;
        for (const auto& end : plan.ends)
            half.push_back(around[end.first] / 2);
        const bool mirrored = mSymmetric && onPlane(mChains[plan.ends[0].first]);
        double best = kNone;
        flow = {};
        if (plan.cross)
        {
            if (half[1] != half[3])
                return kNone;
            for (int low = 1; low < half[0]; ++low)
                for (int high = 1; high < half[2]; ++high)
                {
                    const int middle = half[0] - 2 * low, across = half[1] - low - high;
                    if (middle != half[2] - 2 * high || middle < 1 || across < 1 || (mirrored && middle % 2))
                        continue;
                    if (const double cost = 0.02 * std::abs(across - 0.5 * half[1]) + (middle < 2 ? 0.1 : 0.0); cost < best)
                    {
                        best = cost;
                        flow = {Flow::Kind::Cross, {low, high, high, low}, {}};
                    }
                }
            return best;
        }
        const int gaps = int(half.size()) - 2;
        int sum = 0, thinnest = 1000;
        for (size_t i = 1; i < half.size(); ++i)
        {
            sum += half[i];
            thinnest = std::min(thinnest, half[i] + (i > 1 && i + 1 < half.size() ? 0 : 1000 * (gaps == 1)));
        }
        if (mirrored && gaps == 1 && half[1] != half[2])
            return kNone;
        for (int turn = 1; turn < 5; ++turn)
            for (int gap = 1; gap < 9; ++gap)
            {
                bool fits = half[0] == sum - gaps * (2 * turn - gap) && !(mirrored && gaps % 2 && gap % 2);
                for (size_t i = 1; i < half.size(); ++i)
                    fits = fits && half[i] - turn * (int(i > 1) + int(i + 1 < half.size())) >= 1;
                if (!fits)
                    continue;
                if (const double cost = 0.04 * (turn - 1) + 0.08 * std::abs(gap - (gaps > 1 ? 1 : 2)); cost < best)
                {
                    best = cost;
                    flow = {Flow::Kind::Split, std::vector<int>(size_t(gaps), turn), std::vector<int>(size_t(gaps), gap)};
                }
            }
        return best;
    }

    /** The chain across the mirror plane from each, or itself. */
    std::vector<size_t> mirrors() const
    {
        std::vector<size_t> out(mChains.size());
        for (size_t a = 0; a < out.size(); ++a)
        {
            out[a] = a;
            for (size_t b = 0; mSymmetric && b < out.size(); ++b)
            {
                auto apart = [&](const glm::dvec3& p, glm::dvec3 q) {
                    q[mAxis] = -q[mAxis];
                    return glm::length(p - q);
                };
                if (b != a && apart(mChains[a].pos.front(), mChains[b].pos.front()) < mTolerance &&
                    apart(mChains[a].pos.back(), mChains[b].pos.back()) < mTolerance)
                    out[a] = b;
            }
        }
        return out;
    }

    /** Picks the edges round every limb together, near the size wanted, so that they run on into each other at the branches. */
    void planBranches()
    {
        for (size_t j = 0; j < mJoints.size(); ++j)
        {
            if (mDegree[j] < 3)
                continue;
            Plan plan;
            plan.ends = limbsRound(int(j));
            auto rank = [&](const std::pair<size_t, bool>& e) {
                const Chain& c = mChains[e.first];
                return c.girth * (isPalm(c) ? 100.0 : 1.0) * (mSymmetric && onPlane(c) ? 10.0 : 1.0);
            };
            std::rotate(plan.ends.begin(), std::max_element(plan.ends.begin(), plan.ends.end(), [&](const auto& x, const auto& y) { return rank(x) < rank(y); }),
                        plan.ends.end());
            plan.cross = plan.ends.size() == 4 && !mJoints[j].hand;
            mPlans[int(j)] = std::move(plan);
        }

        std::vector<double> fingers;
        for (const Chain& c : mChains)
            if (c.web)
                fingers.push_back(c.girth / double(c.around));
        const std::vector<size_t> mirror = mirrors();
        const int least = std::max(4, mOpt.edgesAround + (mOpt.edgesAround & 1));
        struct Choice
        {
            size_t chain;
            std::vector<std::pair<double, int>> counts;
        };
        std::vector<Choice> choices;
        std::vector<int> around;
        for (size_t i = 0; i < mChains.size(); ++i)
        {
            const Chain& c = mChains[i];
            around.push_back(c.around);
            if (mirror[i] < i)
                continue;
            Choice choice{i, {}};
            const bool plane = mSymmetric && onPlane(c);
            const double ideal = std::max(c.hand && !fingers.empty() && isPalm(c) ? c.girth / median(fingers) : c.girth / mH, double(least));
            const int step = plane ? 4 : 2;
            for (int n = step; !c.web && n <= 64; n += step)
                if (n >= least && n > 0.55 * ideal && n < 1.7 * ideal)
                    choice.counts.push_back({std::pow(std::log(double(n) / ideal), 2.0), n});
            if (choice.counts.empty())
                choice.counts.push_back({0.0, plane ? (c.around + 3) / 4 * 4 : c.around});
            std::sort(choice.counts.begin(), choice.counts.end());
            choices.push_back(std::move(choice));
        }
        // A branch is settled once the last of its limbs is chosen.
        std::vector<std::vector<int>> settles(choices.size());
        for (const auto& [joint, plan] : mPlans)
        {
            size_t last = 0;
            for (size_t k = 0; k < choices.size(); ++k)
                for (const auto& end : plan.ends)
                    if (choices[k].chain == end.first || choices[k].chain == mirror[end.first])
                        last = std::max(last, k);
            settles[last].push_back(joint);
        }
        double best = 1e300;
        std::vector<int> bestAround = around;
        int tries = 0;
        auto choose = [&](auto&& self, size_t k, double cost) -> void {
            if (cost >= best || ++tries > 300000)
                return;
            if (k == choices.size())
            {
                best = cost;
                bestAround = around;
                return;
            }
            for (const auto& [off, n] : choices[k].counts)
            {
                around[choices[k].chain] = around[mirror[choices[k].chain]] = n;
                double more = off;
                Flow flow;
                for (int j : settles[k])
                    more += flowFor(mPlans.at(j), around, flow);
                self(self, k + 1, cost + more);
            }
        };
        choose(choose, 0, 0.0);
        for (size_t i = 0; i < mChains.size(); ++i)
            mChains[i].around = bestAround[i];
        for (auto& [joint, plan] : mPlans)
            flowFor(plan, bestAround, plan.flow);
    }

    /** Whether every joint has a mirror partner across X = 0 or Z = 0 (or lies on it), within a few percent of the skeleton's size. */
    bool skeletonSymmetric() const
    {
        if (mJoints.size() < 2)
            return false;
        glm::dvec3 lo(1e300), hi(-1e300);
        for (const Joint& j : mJoints)
        {
            lo = glm::min(lo, j.pos);
            hi = glm::max(hi, j.pos);
        }
        const double tol = 0.02 * glm::length(hi - lo);
        mTolerance = tol;
        // Characters face along Z with Y up (X mirrors them), or along X (Z mirrors them).
        for (int axis : {0, 2})
        {
            size_t paired = 0;
            for (const Joint& j : mJoints)
            {
                glm::dvec3 m = j.pos;
                m[axis] = -m[axis];
                for (const Joint& k : mJoints)
                    if (glm::length(k.pos - m) < tol)
                    {
                        ++paired;
                        break;
                    }
            }
            if (paired >= mJoints.size() * 95 / 100)
            {
                mAxis = axis;
                return true;
            }
        }
        return false;
    }

    bool onPlane(const Chain& c) const
    {
        return std::all_of(c.pos.begin(), c.pos.end(), [&](const glm::dvec3& p) { return std::abs(p[mAxis]) < mTolerance; });
    }

    /** Whether the meshes themselves mirror across the axis the skeleton does: a pouch on one hip doesn't. */
    bool skinSymmetric() const
    {
        size_t off = 0, n = 0;
        const size_t step = std::max<size_t>(1, mSurface.pointCapacity() / 2000);
        for (size_t p = 0; p < mSurface.pointCapacity(); p += step)
            if (mSurface.pointValid(Index(p)))
            {
                glm::dvec3 q = mSurface.position(Index(p));
                q[mAxis] = -q[mAxis];
                geo::BvhClosest hit;
                ++n;
                off += !mBvh.closestPoint(q, hit, 2.0 * mTolerance);
            }
        return off * 50 <= n;
    }

    /** Moves the points nearest the mirror plane onto it, so mirroring doesn't cut slivers off the faces along it. */
    void settleOnPlane(geo::Mesh& m) const
    {
        struct Near
        {
            double ratio;
            Index point, other;
        };
        std::vector<Near> near;
        for (Index e = 0; e < m.edgeCapacity(); ++e)
        {
            if (!m.edgeValid(e))
                continue;
            const Index a = m.edgePoint(e, 0), b = m.edgePoint(e, 1);
            const double da = m.position(a)[mAxis], db = m.position(b)[mAxis];
            if (da * db >= 0.0)
                continue;
            const double t = std::abs(da) / (std::abs(da) + std::abs(db));
            near.push_back(t < 0.5 ? Near{t, a, b} : Near{1.0 - t, b, a});
        }
        std::sort(near.begin(), near.end(), [](const Near& x, const Near& y) { return std::tie(x.ratio, x.point) < std::tie(y.ratio, y.point); });
        for (const Near& n : near)
        {
            glm::dvec3 p = m.position(n.point);
            if (n.ratio > 0.4 || p[mAxis] * m.position(n.other)[mAxis] >= 0.0)
                continue;
            p[mAxis] = 0.0;
            m.setPosition(n.point, p);
        }
    }

    /** Winds every face the same way, outward, and makes the mesh. */
    void assemble()
    {
        std::vector<std::vector<Index>> faces;
        for (auto& f : mFaces)
        {
            std::vector<Index> g;
            for (Index p : f)
                if (g.empty() || g.back() != p)
                    g.push_back(p);
            while (g.size() > 1 && g.front() == g.back())
                g.pop_back();
            if (g.size() >= 3)
                faces.push_back(std::move(g));
        }
        std::unordered_map<uint64_t, std::vector<std::pair<size_t, bool>>> edges;
        auto key = [](Index a, Index b) { return (uint64_t(std::min(a, b)) << 32) | std::max(a, b); };
        for (size_t f = 0; f < faces.size(); ++f)
            for (size_t k = 0; k < faces[f].size(); ++k)
            {
                const Index a = faces[f][k], b = faces[f][(k + 1) % faces[f].size()];
                edges[key(a, b)].push_back({f, a < b});
            }
        std::vector<int> flip(faces.size(), -1);
        for (size_t seed = 0; seed < faces.size(); ++seed)
        {
            if (flip[seed] >= 0)
                continue;
            std::vector<size_t> part{seed};
            flip[seed] = 0;
            for (size_t i = 0; i < part.size(); ++i)
            {
                const size_t f = part[i];
                for (size_t k = 0; k < faces[f].size(); ++k)
                {
                    const Index a = faces[f][k], b = faces[f][(k + 1) % faces[f].size()];
                    for (auto [g, raw] : edges[key(a, b)])
                        if (flip[g] < 0)
                        {
                            flip[g] = int(raw ^ (a < b) ^ bool(flip[f]) ^ true);
                            part.push_back(g);
                        }
                }
            }
            double volume = 0.0;
            for (size_t f : part)
            {
                const auto& v = faces[f];
                for (size_t k = 1; k + 1 < v.size(); ++k)
                    volume += glm::dot(mPts[v[0]], glm::cross(mPts[v[k]], mPts[v[k + 1]])) * (flip[f] ? -1.0 : 1.0);
            }
            if (volume < 0.0)
                for (size_t f : part)
                    flip[f] ^= 1;
        }
        // Drawn in from the fused shape, which stands a voxel or so off the skin.
        tbb::parallel_for(size_t(0), mPts.size(), [&](size_t i) {
            if (geo::BvhClosest hit; mSkinBvh.closestPoint(mPts[i], hit, mSnap))
                mPts[i] = hit.point;
        });
        geo::Mesh& m = mRes.mesh;
        for (const glm::dvec3& p : mPts)
            m.addPoint(p);
        size_t failed = 0;
        for (size_t f = 0; f < faces.size(); ++f)
        {
            std::vector<Index> v = faces[f];
            if (flip[f])
                std::reverse(v.begin(), v.end());
            if (m.addFace(v) == geo::kInvalid)
                ++failed;
        }
        m.removeAllLoose();
        m.compact();
        if (failed)
            mRes.notes.push_back(std::to_string(failed) + " faces overlapped others and were left out");
        // One half mirrored: the two sides are built apart and their rings and patches never quite agree.
        if (mSymmetric && m.numFaces() > 0)
        {
            settleOnPlane(m);
            geo::symmetrizeTopology(m, mAxis, 1, 1e-3 * mH);
            mRes.symmetricAxis = mAxis;
        }
    }
};
} // namespace

Result build(const geo::Mesh& surface, const geo::Mesh& skin, double snap, const std::vector<Joint>& joints, const Options& o)
{
    return Builder(surface, skin, snap, joints, o).run();
}
} // namespace lila::scene::weightproxy::cage
