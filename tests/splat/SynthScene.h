#pragma once

#include "splat/SplatData.h"
#include "splat/SplatNode.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <random>
#include <vector>

/**
 * Splats laid flat on rectangles, as a capture of walls, floors and objects comes out: a small house with a doorway and a
 * window, its floor and ceiling, a street outside and a parked car. cm, Y up.
 */
namespace splattest
{
struct Rect
{
    glm::vec3 origin, u, v; // corner and the two edges
};

inline void addRect(lila::splat::SplatSet& s, const Rect& r, std::mt19937& rng, float spacing = 5.0f, const std::vector<Rect>& holes = {})
{
    std::uniform_real_distribution<float> jitter(-0.3f, 0.3f);
    const glm::vec3 n = glm::normalize(glm::cross(r.u, r.v));
    const float lu = glm::length(r.u), lv = glm::length(r.v);
    const glm::vec3 du = r.u / lu, dv = r.v / lv;
    const glm::quat q = glm::quat_cast(glm::mat3(du, dv, n));
    for (float a = spacing * 0.5f; a < lu; a += spacing)
        for (float b = spacing * 0.5f; b < lv; b += spacing)
        {
            const glm::vec3 p = r.origin + du * a + dv * b;
            bool inHole = false;
            for (const Rect& h : holes)
            {
                const glm::vec3 d = p - h.origin;
                const float hu = glm::dot(d, glm::normalize(h.u)), hv = glm::dot(d, glm::normalize(h.v));
                inHole = inHole || (hu >= 0 && hv >= 0 && hu <= glm::length(h.u) && hv <= glm::length(h.v));
            }
            if (inHole)
                continue;
            s.position.push_back(p + n * jitter(rng));
            s.scale.push_back({spacing * 0.5f, spacing * 0.5f, 0.2f});
            s.rotation.push_back(q);
            s.opacity.push_back(0.9f);
            s.color.push_back({0.6f, 0.55f, 0.5f});
        }
}

/** A box's six faces. */
inline void addBox(lila::splat::SplatSet& s, glm::vec3 lo, glm::vec3 hi, std::mt19937& rng)
{
    const glm::vec3 d = hi - lo;
    addRect(s, {lo, {d.x, 0, 0}, {0, 0, d.z}}, rng);
    addRect(s, {{lo.x, hi.y, lo.z}, {0, 0, d.z}, {d.x, 0, 0}}, rng);
    addRect(s, {lo, {0, d.y, 0}, {d.x, 0, 0}}, rng);
    addRect(s, {{lo.x, lo.y, hi.z}, {d.x, 0, 0}, {0, d.y, 0}}, rng);
    addRect(s, {lo, {0, 0, d.z}, {0, d.y, 0}}, rng);
    addRect(s, {{hi.x, lo.y, lo.z}, {0, d.y, 0}, {0, 0, d.z}}, rng);
}

/** A ball of splats facing out: something round, like a bush or a rock, that no plane explains. */
inline void addBall(lila::splat::SplatSet& s, glm::vec3 centre, float radius, std::mt19937& rng)
{
    std::normal_distribution<float> g(0.0f, 1.0f);
    const int count = int(4.0f * 3.14159f * radius * radius / 16.0f);
    for (int i = 0; i < count; ++i)
    {
        const glm::vec3 n = glm::normalize(glm::vec3(g(rng), g(rng), g(rng)));
        const glm::vec3 t = glm::normalize(glm::cross(n, std::abs(n.y) < 0.9f ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0)));
        s.position.push_back(centre + n * radius);
        s.scale.push_back({2.5f, 2.5f, 0.2f});
        s.rotation.push_back(glm::quat_cast(glm::mat3(t, glm::cross(n, t), n)));
        s.opacity.push_back(0.9f);
        s.color.push_back({0.3f, 0.5f, 0.2f});
    }
}

/**
 * The house: 600 x 500 cm inside, 250 cm high, walls along x = 0 and 600 and z = 0 and 500. A doorway 90 cm wide and 210
 * high in the z = 0 wall at x 250-340, a 100 x 100 window in the x = 600 wall at z 200-300, y 100-200. The street in front
 * (z < 0) at y = -15, 1200 x 800, a car-sized box on it at x 100-500, z -500 to -320, and a bush (a ball of radius 60) at
 * (-150, 45, -250).
 */
inline lila::splat::SplatSet house()
{
    std::mt19937 rng(7);
    lila::splat::SplatSet s;
    addRect(s, {{0, 0, 0}, {0, 0, 500}, {600, 0, 0}}, rng);                                      // floor
    addRect(s, {{0, 250, 0}, {600, 0, 0}, {0, 0, 500}}, rng);                                    // ceiling
    addRect(s, {{0, 0, 0}, {600, 0, 0}, {0, 250, 0}}, rng, 5.0f, {{{250, 0, 0}, {90, 0, 0}, {0, 210, 0}}}); // front wall with doorway
    addRect(s, {{0, 0, 500}, {0, 250, 0}, {600, 0, 0}}, rng);                                    // back wall
    addRect(s, {{0, 0, 0}, {0, 250, 0}, {0, 0, 500}}, rng);                                      // left wall
    addRect(s, {{600, 0, 0}, {0, 0, 500}, {0, 250, 0}}, rng, 5.0f, {{{600, 100, 200}, {0, 0, 100}, {0, 100, 0}}}); // right wall with window
    addRect(s, {{-300, -15, -800}, {0, 0, 790}, {1200, 0, 0}}, rng);                             // street
    addBox(s, {100, -15, -500}, {500, 135, -320}, rng);                                           // car
    addBall(s, {-150, 45, -250}, 60, rng);                                                        // bush
    s.format = "synthetic";
    s.frame = lila::splat::Frame::YUp;
    return s;
}

/** The set as a world-space capture, as worldSplats would give it for an untransformed node. */
inline lila::splat::WorldSplats world(const lila::splat::SplatSet& s)
{
    lila::splat::WorldSplats w;
    for (size_t i = 0; i < s.size(); ++i)
    {
        w.position.push_back(glm::dvec3(s.position[i]));
        float c[6];
        s.covariance(i, c);
        w.covariance.push_back({c[0], c[1], c[2], c[3], c[4], c[5]});
        w.color.push_back(s.color[i]);
        w.opacity.push_back(s.opacity[i]);
        w.normal.push_back(s.normal(i));
        glm::vec3 sorted = s.scale[i];
        std::sort(&sorted.x, &sorted.x + 3);
        w.flatness.push_back(sorted.x / sorted.y);
        w.size.push_back(sorted.z);
    }
    return w;
}
} // namespace splattest
