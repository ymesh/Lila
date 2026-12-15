#pragma once

#include "core/Export.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/**
 * Remembers GPU work that crashed inside the driver, so a crash that would repeat on every launch (a shader compiler
 * fault on one driver, say) happens once. A marker file is written before the work and removed after it; a marker
 * left behind by a process that crashed (a crash report about it was written after the marker) means that work crashed,
 * and it stays blocked on this GPU, driver version and driver shader compiler until one changes, or the work's own
 * content does. A process closed or killed mid-work leaves no report, and its marker is dropped. Markers live in the
 * user config dir under gpu-guard.
 */
namespace lila::render
{
/** The driver guard name of the path tracer's pipeline build. */
inline constexpr std::string_view kPathTracerGuard = "path tracer";
/** The driver guard name of the volume pipeline's build. */
inline constexpr std::string_view kVolumesGuard = "volumes";
/** The driver guard name of the viewport's own pipelines. A block on it selects the Basic renderer. */
inline constexpr std::string_view kViewportGuard = "viewport";
}

namespace lila::render::driverGuard
{
/** Sets this run's GPU and driver identity, which a block is tied to. Call once the device is chosen. */
LILA_UI_API void setDevice(std::string key);
LILA_UI_API std::string device();

/** Identifies what `what` builds (its shader's hash), so a block also ends when that changes. Call before blocked(). */
LILA_UI_API void setContent(std::string_view what, std::string content);

/** The driver's name, version and shader compiler, for usage statistics. Empty until the device is chosen. */
LILA_UI_API void setDriver(std::string driver);
LILA_UI_API std::string driver();

/** What became of `what` this run: "built", "failed", "blocked", or empty when it wasn't attempted. */
LILA_UI_API void setOutcome(std::string_view what, bool built);
LILA_UI_API std::string outcome(std::string_view what);

/** True when `what` crashed the driver on this GPU and driver with this content, in this run's start-up check or an earlier one. */
LILA_UI_API bool blocked(std::string_view what);

/** Marks `what` as in progress; a crash before end() blocks it for the next launch. */
LILA_UI_API void begin(std::string_view what);
LILA_UI_API void end(std::string_view what);

/** Lifts a block on `what`, so the next launch tries it again. */
LILA_UI_API void clear(std::string_view what);

/** The guard name of one compute shader's pipeline build: its entry point and SPIR-V hash. */
LILA_UI_API std::string computeName(std::string_view entry, uint64_t codeHash);
/** Entry points of the compute shaders that crashed the driver on this GPU and driver, including crashes not looked up yet this run. */
LILA_UI_API std::vector<std::string> blockedCompute();
/** Lifts every compute shader block. */
LILA_UI_API void clearCompute();

/** begin() and end() around a scope; does nothing when on is false. */
class Scope
{
public:
    explicit Scope(std::string_view what, bool on = true) : mWhat(what), mOn(on)
    {
        if (mOn)
            begin(mWhat);
    }
    ~Scope()
    {
        if (mOn)
            end(mWhat);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    std::string_view mWhat;
    bool mOn;
};
} // namespace lila::render::driverGuard
