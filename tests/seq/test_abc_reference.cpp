#include <doctest/doctest.h>

#include "TestUtil.h"

#include "geo/Primitives.h"
#include "io/References.h"
#include "math/MathCore.h"
#include "maya/Maya.h"
#include "ops/Undo.h"
#include "scene/Anim.h"
#include "scene/MeshCache.h"
#include "seq/Alembic.h"

#include <Alembic/AbcCoreOgawa/All.h>
#include <Alembic/AbcGeom/All.h>

#include <fstream>

using namespace lila;
using json = nlohmann::json;
using namespace testutil;
namespace fs = std::filesystem;
namespace AbcG = Alembic::AbcGeom;

namespace
{
constexpr double kFps = 24.0;

fs::path freshDir(const char* name)
{
    const fs::path dir = fs::temp_directory_path() / "lila_abc_reference" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

void writeTriangle(AbcG::OPolyMeshSchema& schema, float lift)
{
    const std::vector<Imath::V3f> points = {{0, lift, 0}, {2, 0, 0}, {0, 0, 3}};
    const std::vector<int32_t> indices = {0, 1, 2}, counts = {3};
    schema.set(AbcG::OPolyMeshSchema::Sample(AbcG::P3fArraySample(points), AbcG::Int32ArraySample(indices), AbcG::Int32ArraySample(counts)));
}

/**
 * As Maya's exporter writes it: |Rig (moving, turned zyx about a pivot, scaled about another) over |Rig|Still and
 * |Rig|Wave, whose points move, and a hidden |Gone.
 */
void writeMayaLike(const fs::path& file)
{
    AbcG::OArchive archive(Alembic::AbcCoreOgawa::WriteArchive(), file.string());
    const uint32_t ts = archive.addTimeSampling(AbcG::TimeSampling(1.0 / kFps, 1.0 / kFps));
    AbcG::OXform rig(archive.getTop(), "Rig", ts), still(rig, "Still", ts), wave(rig, "Wave", ts), gone(archive.getTop(), "Gone", ts);
    AbcG::OPolyMesh stillShape(still, "StillShape", ts), waveShape(wave, "WaveShape", ts), goneShape(gone, "GoneShape", ts);
    AbcG::CreateVisibilityProperty(gone, ts).set(int8_t(AbcG::kVisibilityHidden));
    for (int k = 0; k < 3; ++k)
    {
        const Imath::V3d rp(1, 2, 3), sp(4, 0, -1);
        AbcG::XformSample s;
        s.addOp(AbcG::XformOp(AbcG::kTranslateOperation, AbcG::kTranslateHint), Imath::V3d(5.0 * k, 10, 1));
        s.addOp(AbcG::XformOp(AbcG::kTranslateOperation, AbcG::kRotatePivotPointHint), rp);
        s.addOp(AbcG::XformOp(AbcG::kRotateXOperation, AbcG::kRotateHint), 20.0);
        s.addOp(AbcG::XformOp(AbcG::kRotateYOperation, AbcG::kRotateHint), 110.0);
        s.addOp(AbcG::XformOp(AbcG::kRotateZOperation, AbcG::kRotateHint), -30.0);
        s.addOp(AbcG::XformOp(AbcG::kTranslateOperation, AbcG::kRotatePivotPointHint), -rp);
        s.addOp(AbcG::XformOp(AbcG::kTranslateOperation, AbcG::kScalePivotPointHint), sp);
        s.addOp(AbcG::XformOp(AbcG::kScaleOperation, AbcG::kScaleHint), Imath::V3d(1, 2, 3));
        s.addOp(AbcG::XformOp(AbcG::kTranslateOperation, AbcG::kScalePivotPointHint), -sp);
        rig.getSchema().set(s);
        writeTriangle(waveShape.getSchema(), float(k));
    }
    writeTriangle(stillShape.getSchema(), 1.0f);
    writeTriangle(goneShape.getSchema(), 1.0f);
}

std::vector<glm::dvec3> worldPoints(const std::string& name, double time)
{
    g().setTime(time);
    const geo::Mesh m = meshOf(name);
    const glm::dmat4 w = worldOf(name);
    std::vector<glm::dvec3> out;
    for (const glm::dvec3& p : m.positions())
        out.push_back(glm::dvec3(w * glm::dvec4(p, 1.0)));
    return out;
}

/** The nodes' points against the file's own, read flat, at every sample. */
void checkInPlace(const fs::path& file, const glm::dmat3& toScene, const std::string& ns, const glm::dvec3& moved = glm::dvec3(0.0))
{
    for (int k = 0; k < 3; ++k)
        for (const char* name : {"Still", "Wave"})
        {
            CAPTURE(k);
            CAPTURE(name);
            const double t = (k + 1) / kFps;
            const auto want = seq::abc::readMeshes(file, t, name);
            REQUIRE(want.size() == 1);
            const auto have = worldPoints(ns + ":" + name, t);
            REQUIRE(have.size() == want[0].mesh.numPoints());
            for (size_t p = 0; p < have.size(); ++p)
                CHECK(glm::length(have[p] - toScene * (want[0].mesh.position(geo::Index(p)) + moved)) < 1e-4);
        }
    g().setTime(0.0);
}

glm::dmat3 yUpToScene()
{
    const math::AxisBasis& b = math::axisBasis(math::upAxis());
    return glm::dmat3(-b.right, b.up, b.forward);
}
} // namespace

TEST_CASE("an Alembic file references with its hierarchy, pivots and animation, and keeps edits")
{
    const fs::path dir = freshDir("direct"), file = dir / "cache.abc";
    writeMayaLike(file);
    run("newScene");
    const json playback = run("playbackOptions", {{"query", true}});
    REQUIRE(run("createReference", {{"args", {file.generic_string()}}, {"namespace", "c"}}) == "c");
    CHECK(run("playbackOptions", {{"query", true}}) == playback);
    CHECK(run("listRelatives", {{"args", {"c:Wave"}}, {"parent", true}}) == json::array({"c:Rig"}));
    CHECK(count("meshCache") == 1);
    CHECK_FALSE(g().find("c:Gone")->as<bool>(scene::Transform::kVisibility));
    checkInPlace(file, yUpToScene(), "c");

    run("setAttr", {{"args", {"c:Still.tx", 7}}});
    const std::string shot = (dir / "shot.lila").generic_string();
    run("saveScene", {{"args", {shot}}});
    run("openScene", {{"args", {shot}}});
    CHECK(get("c:Still.tx") == doctest::Approx(7));
    CHECK(count("meshCache") == 1);
    run("setAttr", {{"args", {"c:Still.tx", 0}}});
    checkInPlace(file, yUpToScene(), "c");
    run("newScene");
}

TEST_CASE("an exported Alembic file references back where it was, whatever its profile and scale")
{
    const fs::path dir = freshDir("roundtrip");
    for (const char* profile : {"ue5", "ue6", "generic"})
    {
        CAPTURE(profile);
        run("newScene");
        const std::string box = made(run("polyCube", {{"name", "Box"}}));
        run("setAttr", {{"args", {box + ".translate", {10, 20, 30}}}});
        const auto want = worldPoints(box, 0.0);
        const std::string file = (dir / (std::string(profile) + ".abc")).generic_string();
        run("exportAlembic", {{"args", {box}}, {"path", file}, {"profile", profile}, {"scale", 0.1}, {"start", 0}, {"end", 2}});
        run("newScene");
        run("createReference", {{"args", {file}}, {"namespace", "b"}});
        const auto have = worldPoints("b:Box", 0.0);
        REQUIRE(have.size() == want.size());
        for (size_t p = 0; p < have.size(); ++p)
            CHECK(glm::length(have[p] - want[p]) < 1e-3);
        CHECK(count("meshCache") == 0);
    }
    run("newScene");
}

TEST_CASE("maya references: an Alembic reference comes in where Maya has it, with its edits")
{
    const fs::path dir = freshDir("maya"), file = dir / "cache.abc";
    writeMayaLike(file);
    auto writeScene = [&](const char* name, const std::string& edits, int n) {
        std::ofstream(dir / name) << "//Maya ASCII 2026 scene\n"
                                     "file -r -ns \"fx\" -dr 1 -rfn \"fxRN\" -typ \"Alembic\" \"cache.abc\";\n"
                                     "currentUnit -l centimeter -a degree -t film;\n"
                                     "createNode reference -n \"fxRN\";\n"
                                     "\tsetAttr \".ed\" -type \"dataReferenceEdits\" \"fxRN\" \"fxRN\" 0 \"fxRN\" "
                                  << n << "\n" << edits << ";\n";
    };
    writeScene("plain.ma", "\t\t2 \"|fx:Gone\" \"visibility\" \" 1\"", 1);
    writeScene("edited.ma", "\t\t2 \"|fx:Rig\" \"translateY\" \" 14\"\n\t\t2 \"|fx:Rig|fx:Wave\" \"translateX\" \" 6\"", 2);

    const math::UpAxis was = math::upAxis();
    for (math::UpAxis up : {math::UpAxis::Z, math::UpAxis::Y})
        for (const char* mode : {"reference", "import"})
        {
            CAPTURE(int(up));
            CAPTURE(mode);
            math::setUpAxis(up);
            maya::ImportOptions o;
            o.references = mode;
            run("newScene");
            maya::ImportResult r = maya::importMaya(g(), dir / "plain.ma", o);
            REQUIRE(r.ok);
            CHECK(r.skipped.empty());
            CHECK(g().find("fx:Gone")->as<bool>(scene::Transform::kVisibility));
            CHECK((g().find("fx:Rig")->referenceId() != 0) == (std::string(mode) == "reference"));
            checkInPlace(file, yUpToScene(), "fx");

            // Maya moves Rig from 10 to 14 up, its other channels as the file has them.
            run("newScene");
            r = maya::importMaya(g(), dir / "edited.ma", o);
            REQUIRE(r.ok);
            CHECK(r.skipped.empty());
            const double t = 2.0 / kFps;
            const glm::dmat4 F(yUpToScene());
            const auto still = seq::abc::readMeshes(file, t, "Still");
            const auto have = worldPoints("fx:Still", t);
            for (size_t p = 0; p < have.size(); ++p)
                CHECK(glm::length(have[p] - glm::dvec3(F * glm::dvec4(still[0].mesh.position(geo::Index(p)) + glm::dvec3(0, 4, 0), 1.0))) < 1e-4);
            CHECK(glm::length(g().find("fx:Wave")->as<glm::dvec3>(scene::Transform::kTranslate) - glm::dvec3(F * glm::dvec4(6, 0, 0, 1))) < 1e-9);
        }
    run("newScene");
    math::setUpAxis(was);
}
