#pragma once

#include "core/Export.h"

#include <cstdint>
#include <string>
#include <vector>

namespace lila
{
struct Args;
}

namespace lila::scene::contacts
{
enum class Kind : uint8_t
{
    Intersecting,
    Inside,
    Contact,
    Gap,
    None,
};

/** How two meshes sit against each other. */
struct Contact
{
    std::string a, b;
    Kind kind = Kind::None;
    /** World cm between them, for Contact and Gap. */
    double distance = 0.0;
    /** For Inside: 0 when a is inside b, 1 when b is inside a. */
    int inner = 0;
    /** 0 when a's world box is the smaller, else 1: the one to move. */
    int smaller = 0;
};

/** The pairs among the meshes that cross, nest, touch or stand within gap=, crossings first. */
LILA_SCENE_API std::vector<Contact> check(const Args& a);
LILA_SCENE_API const char* kindName(Kind k);
/** contactCheck. */
LILA_SCENE_API void registerCommands();
} // namespace lila::scene::contacts
