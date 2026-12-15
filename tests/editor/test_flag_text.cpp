#include "ops/Command.h"
#include "ui/editor/FlagText.h"

#include <doctest/doctest.h>

using namespace lila;

TEST_CASE("flag text gives the Python type with bounds and a number or switch default")
{
    FlagDef f;
    f.type = ArgType::Bool;
    f.defaultValue = false;
    CHECK(ui::flagText::spec(f) == "bool = False");

    f.type = ArgType::Int;
    f.defaultValue = 512;
    CHECK(ui::flagText::spec(f) == "int = 512");

    f.type = ArgType::Float;
    f.defaultValue = 0.5;
    f.min = 0.0;
    f.max = 1.0;
    CHECK(ui::flagText::spec(f) == QString("float 0") + QChar(0x2013) + "1 = 0.5");

    FlagDef path;
    path.type = ArgType::String;
    path.defaultValue = "C:/out.png";
    CHECK(ui::flagText::spec(path) == "str");

    FlagDef any;
    CHECK(ui::flagText::spec(any).isEmpty());
}

TEST_CASE("flag text lists a choice flag's choices instead of its doc")
{
    FlagDef f;
    f.type = ArgType::String;
    f.choices = {"active", "persp", "top"};
    f.doc = "The view. Long explanation.";
    CHECK(ui::flagText::spec(f) == "enum");
    CHECK(ui::flagText::summary(f) == QString("active ") + QChar(0x00B7) + " persp " + QChar(0x00B7) + " top");

    f.choices.clear();
    CHECK(ui::flagText::summary(f) == "The view.");
}
