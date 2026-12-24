#include "retopo/PatchSmooth.h"

#include "core/Profile.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace lila::retopo::detail
{
CreasedSheets::CreasedSheets(const Surface& s)
{
    LILA_ZONE();

    // Sheets: triangles joined across edges that aren't creases.
    std::vector<std::vector<Index>> beside(s.tris.size());
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (!s.edgeFeature[e] && s.edgeTriCount[e] == 2)
        {
            beside[s.edgeTris[e][0]].push_back(s.edgeTris[e][1]);
            beside[s.edgeTris[e][1]].push_back(s.edgeTris[e][0]);
        }
    mSheetOfTri.assign(s.tris.size(), -1);
    std::vector<int> local(s.vertexCount(), -1);
    for (Index t0 = 0; t0 < Index(s.tris.size()); ++t0)
    {
        if (mSheetOfTri[t0] >= 0)
            continue;
        const int id = int(mMeshes.size());
        std::vector<Index> tris{t0};
        mSheetOfTri[t0] = id;
        for (size_t k = 0; k < tris.size(); ++k)
            for (Index u : beside[tris[k]])
                if (mSheetOfTri[u] < 0)
                {
                    mSheetOfTri[u] = id;
                    tris.push_back(u);
                }
        std::vector<glm::dvec3> pos;
        std::vector<Index> corners, used;
        for (Index t : tris)
            for (Index v : s.tris[t])
            {
                if (local[v] < 0)
                {
                    local[v] = int(pos.size());
                    pos.push_back(s.pos[v]);
                    used.push_back(v);
                }
                corners.push_back(Index(local[v]));
            }
        for (Index v : used)
            local[v] = -1;
        mMeshes.push_back(geo::Mesh::fromPolygons(pos, std::vector<Index>(tris.size(), 3), corners));
    }
    for (const geo::Mesh& m : mMeshes)
        mBvh.emplace_back(m);
    mWraps.assign(mMeshes.size(), 0);
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (s.edgeFeature[e] && s.edgeTriCount[e] == 2 && mSheetOfTri[s.edgeTris[e][0]] == mSheetOfTri[s.edgeTris[e][1]])
            mWraps[mSheetOfTri[s.edgeTris[e][0]]] = 1;
    // Crease runs: from corner to corner through points where two creases meet, then loops.
    mPlace.assign(s.vertexCount(), {});
    std::vector<int> degree(s.vertexCount(), 0);
    for (size_t e = 0; e < s.edges.size(); ++e)
        if (s.edgeFeature[e])
        {
            ++degree[s.edges[e][0]];
            ++degree[s.edges[e][1]];
        }
    auto fixed = [&](Index v) { return degree[v] != 2 || s.feature[v] == FeatureKind::Corner; };
    std::vector<uint8_t> walked(s.edges.size(), 0);
    auto walk = [&](Index from, Index e) {
        const int id = int(mRuns.size());
        Run run;
        run.points.push_back(s.pos[from]);
        run.along.push_back(0.0);
        if (!fixed(from))
            mPlace[from] = {id, 0.0};
        for (Index at = from; e != kInvalid;)
        {
            walked[e] = 1;
            const Index next = s.edges[e][0] == at ? s.edges[e][1] : s.edges[e][0];
            mSegment[(uint64_t(at) << 32) | next] = {id, run.points.size() - 1};
            run.along.push_back(run.along.back() + glm::distance(s.pos[at], s.pos[next]));
            run.points.push_back(s.pos[next]);
            at = next;
            e = kInvalid;
            if (at == from)
                run.closed = !fixed(from);
            else if (!fixed(at))
            {
                mPlace[at] = {id, run.along.back()};
                for (Index k = s.adjStart[at]; k < s.adjStart[at + 1]; ++k)
                    if (s.edgeFeature[s.adjEdge[k]] && !walked[s.adjEdge[k]])
                        e = s.adjEdge[k];
            }
        }
        mRuns.push_back(std::move(run));
    };
    for (int loops = 0; loops < 2; ++loops)
        for (size_t e = 0; e < s.edges.size(); ++e)
            for (Index v : s.edges[e])
                if (s.edgeFeature[e] && !walked[e] && (loops || fixed(v)))
                    walk(v, Index(e));
}

int CreasedSheets::part(const Surface& s, const std::vector<int>& patches, const std::vector<std::vector<Index>>& trisOf)
{
    const auto [it, fresh] = mParts.try_emplace(patches, int(mMeshes.size()));
    if (!fresh)
        return it->second;
    std::unordered_map<Index, Index> local;
    std::vector<glm::dvec3> pos;
    std::vector<Index> corners;
    for (int r : patches)
        for (Index t : trisOf[r])
            for (Index v : s.tris[t])
            {
                const auto [at, first] = local.try_emplace(v, Index(pos.size()));
                if (first)
                    pos.push_back(s.pos[v]);
                corners.push_back(at->second);
            }
    mMeshes.push_back(geo::Mesh::fromPolygons(pos, std::vector<Index>(corners.size() / 3, 3), corners));
    mBvh.emplace_back(mMeshes.back());
    return it->second;
}

CreasedSheets::Place CreasedSheets::along(Index a, Index b, double length) const
{
    if (const auto it = mSegment.find((uint64_t(a) << 32) | b); it != mSegment.end())
        return moved({it->second.first, mRuns[it->second.first].along[it->second.second]}, length);
    if (const auto it = mSegment.find((uint64_t(b) << 32) | a); it != mSegment.end())
        return moved({it->second.first, mRuns[it->second.first].along[it->second.second + 1]}, -length);
    return {};
}

glm::dvec3 CreasedSheets::position(Place p) const
{
    const Run& r = mRuns[p.run];
    const size_t k = std::clamp<size_t>(size_t(std::upper_bound(r.along.begin(), r.along.end(), p.at) - r.along.begin()), 1, r.along.size() - 1);
    const double span = std::max(r.along[k] - r.along[k - 1], 1e-300);
    return glm::mix(r.points[k - 1], r.points[k], std::clamp((p.at - r.along[k - 1]) / span, 0.0, 1.0));
}

CreasedSheets::Place CreasedSheets::moved(Place p, double by) const
{
    const Run& r = mRuns[p.run];
    const double length = r.along.back();
    p.at += by;
    if (r.closed)
        p.at = std::fmod(std::fmod(p.at, length) + length, length);
    else
        p.at = std::clamp(p.at, 0.0, length);
    return p;
}

double CreasedSheets::between(Place a, Place b) const
{
    const Run& r = mRuns[a.run];
    const double d = std::abs(a.at - b.at);
    return r.closed ? std::min(d, r.along.back() - d) : d;
}

std::pair<glm::dvec3, glm::dvec3> CreasedSheets::nearest(int sheet, const glm::dvec3& p) const
{
    geo::BvhClosest hit;
    if (!mBvh[sheet].closestPoint(p, hit))
        return {p, glm::dvec3(0.0)};
    return {hit.point, mMeshes[sheet].faceNormal(hit.face)};
}

void evenQuads(std::vector<glm::dvec3>& points, const std::vector<std::vector<Index>>& faces, const std::vector<int>& sheetOfFace,
               const std::vector<int>& sheetOfPoint, std::vector<CreasedSheets::Place>& places, const CreasedSheets& sheets, int rounds, double softest,
               const std::vector<uint8_t>* held)
{
    LILA_ZONE();

    const size_t n = points.size();
    // Each quad corner a point takes part in: the corner's own point, the one after it and the one before.
    struct Corner
    {
        Index at, after, before;
        Index face;
    };
    std::vector<std::vector<Corner>> around(n);
    std::vector<std::vector<Index>> beside(n);
    for (size_t f = 0; f < faces.size(); ++f)
    {
        const auto& q = faces[f];
        const size_t m = q.size();
        for (size_t k = 0; k < m; ++k)
        {
            const Corner c{q[k], q[(k + 1) % m], q[(k + m - 1) % m], Index(f)};
            around[c.at].push_back(c);
            around[c.after].push_back(c);
            around[c.before].push_back(c);
            beside[c.at].push_back(c.after);
            beside[c.at].push_back(c.before);
        }
    }
    for (auto& b : beside)
    {
        std::sort(b.begin(), b.end());
        b.erase(std::unique(b.begin(), b.end()), b.end());
    }
    // Filled patches are laid on the nearest surface, which beside a crease may be the far side of it.
    for (Index v = 0; v < Index(n); ++v)
        if (places[v].run < 0 && sheetOfPoint[v] >= 0 && sheets.isPart(sheetOfPoint[v]) && !(held && (*held)[v]))
            points[v] = sheets.nearest(sheetOfPoint[v], points[v]).first;
    std::vector<glm::dvec3> normal(faces.size());
    double soft = 0.0;
    // A corner costs least square and with equal sides, more as it closes, and keeps rising through zero so folds open.
    auto cornerCost = [&](const Corner& c, Index v, glm::dvec3* grad) {
        const glm::dvec3 a = points[c.after] - points[c.at], b = points[c.before] - points[c.at], nn = normal[c.face];
        const double reach = 0.5 * (glm::dot(a, a) + glm::dot(b, b));
        const double det = glm::dot(nn, glm::cross(a, b)), floor = soft * reach + 1e-300;
        const double root = std::sqrt(det * det + floor * floor), d = 0.5 * (det + root);
        const double cost = reach / d;
        if (grad)
        {
            const double dd = d / root;
            const glm::dvec3 ga = a / d - cost / d * dd * glm::cross(b, nn), gb = b / d - cost / d * dd * glm::cross(nn, a);
            if (v == c.after)
                *grad += ga;
            else if (v == c.before)
                *grad += gb;
            else
                *grad -= ga + gb;
        }
        return cost;
    };
    std::vector<double> spacing(n, 1.0);
    auto pointCost = [&](Index v, glm::dvec3* grad) {
        double cost = 0.0;
        for (const Corner& c : around[v])
            cost += cornerCost(c, v, grad);
        // A light pull to the middle of its neighbours evens the spacing where the corners don't mind.
        constexpr double kEven = 0.15;
        const double w = kEven / (spacing[v] * spacing[v]);
        for (Index u : beside[v])
        {
            const glm::dvec3 d = points[v] - points[u];
            cost += w * glm::dot(d, d);
            if (grad)
                *grad += 2.0 * w * d;
        }
        return cost;
    };
    // What the edges to the crease points either side cut off their crease, and how unequal they are.
    auto creaseCost = [&](Index v) {
        double cost = 0.0, shortest = 1e300, longest = 0.0;
        for (Index u : beside[v])
            if (places[u].run == places[v].run)
            {
                const double chord = glm::distance(points[u], points[v]), run = sheets.between(places[u], places[v]);
                cost += 40.0 * std::max(0.0, run - chord) / spacing[v];
                shortest = std::min(shortest, run);
                longest = std::max(longest, run);
            }
        if (longest > 0.0 && shortest < longest)
            cost += 0.5 * std::pow(std::log(longest / std::max(shortest, 0.02 * longest)), 2.0);
        return cost;
    };
    // Points by the closed crease they lie on.
    std::vector<std::vector<Index>> onLoop(sheets.runs());
    for (Index v = 0; v < Index(n); ++v)
        if (!held && places[v].run >= 0 && sheets.closed(places[v].run))
            onLoop[places[v].run].push_back(v);
    // Turns a whole rim: rows leaning across a ring straighten only when all its points go round together.
    auto turnLoop = [&](const std::vector<Index>& loop) {
        auto total = [&]() {
            double sum = 0.0;
            for (Index v : loop)
                sum += pointCost(v, nullptr);
            return sum;
        };
        const double step = sheets.length(places[loop.front()].run) / double(loop.size());
        const double before = total();
        std::vector<CreasedSheets::Place> old;
        for (Index v : loop)
            old.push_back(places[v]);
        auto turn = [&](double by) {
            for (size_t k = 0; k < loop.size(); ++k)
            {
                places[loop[k]] = sheets.moved(old[k], by);
                points[loop[k]] = sheets.position(places[loop[k]]);
            }
        };
        double best = before - 1e-9, by = 0.0;
        for (double d : {-0.5, -0.25, -0.1, -0.03, 0.03, 0.1, 0.25, 0.5})
        {
            turn(d * step);
            if (const double cost = total(); cost < best)
            {
                best = cost;
                by = d * step;
            }
        }
        turn(by);
    };
    for (int round = 0; round < rounds; ++round)
    {
        // Folds are opened with a wide soft edge first, which then sharpens.
        soft = std::max(0.02, softest * std::pow(0.8, round));
        for (size_t f = 0; f < faces.size(); ++f)
        {
            glm::dvec3 middle(0.0);
            for (Index v : faces[f])
                middle += points[v] / double(faces[f].size());
            normal[f] = sheets.nearest(sheetOfFace[f], middle).second;
        }
        if (round % 2 == 0)
            for (const std::vector<Index>& loop : onLoop)
                if (loop.size() > 2)
                    turnLoop(loop);
        double moved = 0.0;
        for (Index v = 0; v < Index(n); ++v)
        {
            const bool slides = places[v].run >= 0, free = !slides && sheetOfPoint[v] >= 0;
            if ((!slides && !free) || around[v].empty() || (held && (*held)[v]))
                continue;
            double nearest = 1e300, mean = 0.0;
            for (Index u : beside[v])
            {
                const double d = glm::distance(points[u], points[v]);
                nearest = std::min(nearest, d);
                mean += d / double(beside[v].size());
            }
            spacing[v] = std::max(mean, 1e-300);
            glm::dvec3 grad(0.0);
            const double before = pointCost(v, &grad) + (slides ? creaseCost(v) : 0.0);
            const glm::dvec3 old = points[v];
            const CreasedSheets::Place oldPlace = places[v];
            glm::dvec3 step = -0.12 * mean * mean * grad;
            const double most = 0.25 * mean;
            if (const double len = glm::length(step); len > most)
                step *= most / len;
            double slide = 0.0;
            if (slides)
            {
                // Along the crease, and never past half way to the points either side.
                const double h = 0.02 * mean;
                const glm::dvec3 way = sheets.position(sheets.moved(oldPlace, h)) - sheets.position(sheets.moved(oldPlace, -h));
                if (glm::length(way) <= 0.0)
                    continue;
                slide = glm::dot(step, glm::normalize(way));
                double room = 1e300;
                for (Index u : beside[v])
                    if (sheetOfPoint[u] < 0)
                        room = std::min(room, glm::distance(points[u], old));
                // The crease's own cost has no gradient worked out: measured either side.
                places[v] = sheets.moved(oldPlace, h);
                points[v] = sheets.position(places[v]);
                const double ahead = creaseCost(v);
                places[v] = sheets.moved(oldPlace, -h);
                points[v] = sheets.position(places[v]);
                slide -= 0.12 * mean * mean * (ahead - creaseCost(v)) / (2.0 * h);
                places[v] = oldPlace;
                points[v] = old;
                slide = std::clamp(slide, -0.4 * room, 0.4 * room);
            }
            bool took = false;
            for (int k = 0; k < 5 && !took; ++k)
            {
                const double scale = std::pow(0.4, k);
                if (slides)
                {
                    places[v] = sheets.moved(oldPlace, scale * slide);
                    points[v] = sheets.position(places[v]);
                }
                else
                    points[v] = sheets.nearest(sheetOfPoint[v], old + scale * step).first;
                took = pointCost(v, nullptr) + (slides ? creaseCost(v) : 0.0) < before - 1e-9;
            }
            if (!took)
            {
                points[v] = old;
                places[v] = oldPlace;
            }
            else
                moved = std::max(moved, glm::distance(old, points[v]) / mean);
        }
        if (round > 20 && moved < 0.01)
            break;
    }
}
} // namespace lila::retopo::detail
