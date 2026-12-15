#include "MelTest.h"

#include <chrono>

namespace meltest
{
json& lastCall()
{
    static json call;
    return call;
}

void registerFakes()
{
    static bool done = false;
    if (std::exchange(done, true))
        return;
    using T = mc::FlagType;
    const auto record = [](const char* name, json result) {
        return [name, result](mc::Call& c) {
            json call = json::object();
            call["command"] = name;
            call["objects"] = c.objects;
            call["flags"] = c.flags;
            call["mode"] = c.mode == mc::Query ? "q" : c.mode == mc::Edit ? "e" : "c";
            call["mel"] = mel::running();
            lastCall() = call;
            return result;
        };
    };
    const auto add = [&](const char* name, std::vector<mc::Flag> flags, json result) {
        mc::Command c;
        c.name = name;
        c.flags = std::move(flags);
        c.run = record(name, std::move(result));
        c.undoable = false;
        mc::registerCommand(std::move(c));
    };
    const auto flag = [](const char* name, const char* shortName, T type, bool multi = false, int count = 1, bool queryValue = false) {
        mc::Flag f;
        f.name = name;
        f.shortName = shortName;
        f.type = type;
        f.modes = mc::AllModes;
        f.multi = multi;
        f.count = count;
        f.queryValue = queryValue;
        return f;
    };
    add("fakeCmd",
        {flag("name", "n", T::String), flag("visible", "v", T::Bool), flag("relative", "r", T::Bool), flag("depth", "d", T::Int),
         flag("width", "w", T::Float), flag("translation", "t", T::Vec3), flag("time", "tm", T::Range), flag("times", "ts", T::Range, true),
         flag("point", "p", T::Vec3, true), flag("pair", "pr", T::Tuple, false, 2), flag("pairs", "prs", T::Tuple, true, 2),
         flag("item", "it", T::String, true), flag("values", "vs", T::List), flag("any", "a", T::Any), flag("command", "c", T::Script),
         flag("node", "nd", T::String, false, 1, true)},
        "result");
    add("move", {flag("relative", "r", T::Bool), flag("worldSpace", "ws", T::Bool)}, nullptr);
    add("fakeList", {}, json::array({"a", "b", "c"}));
    add("fakeTuple", {}, json::array({mc::tuple(json::array({1.0, 2.0, 3.0}))}));
    add("fakeNull", {}, nullptr);
    add("fakeInts", {}, json::array({1, 2, true}));
    add("fakeEmpty", {}, json::array());
    add("listRelatives", {flag("parent", "p", T::Bool), flag("path", "pa", T::Bool)}, json::array({"grp"}));
    mc::Command fails;
    fails.name = "fakeFail";
    fails.undoable = false;
    fails.run = [](mc::Call&) -> json { throw lila::CommandError("No object matches name: x"); };
    mc::registerCommand(std::move(fails));
}
} // namespace meltest

using namespace meltest;

TEST_SUITE("mel commands")
{
/** The objects and flags a command got. */
static std::string called(const std::string& source)
{
    registerFakes();
    lastCall() = json();
    mel::eval(source);
    return lastCall()["objects"].dump() + " " + lastCall()["flags"].dump();
}

TEST_CASE("command syntax arguments")
{
    CHECK(called("fakeCmd;") == "[] {}");
    CHECK(called("fakeCmd a b.c |x|y *_jnt ns:z;") == "[\"a\",\"b.c\",\"|x|y\",\"*_jnt\",\"ns:z\"] {}");
    CHECK(called("fakeCmd pCube1.vtx[0:5] .tx;") == "[\"pCube1.vtx[0:5]\",\".tx\"] {}");
    CHECK(called("fakeCmd 1 -2 1.5 -.5 1e3;") == "[1,-2,1.5,-0.5,1000.0] {}");
    CHECK(called("fakeCmd 1:10 \"quoted word\";") == "[\"1:10\",\"quoted word\"] {}");
    CHECK(called("$melO = \"obj\"; fakeCmd ($melO + \".tx\") 5;") == "[\"obj.tx\",5] {}");
    CHECK(called("fakeCmd ($melO) ($melO);") == "[\"obj\",\"obj\"] {}");
    CHECK(called("fakeCmd($melO, 5);") == "[\"obj\",5] {}");
    CHECK(called("fakeCmd ($melO);") == "[\"obj\"] {}");
    CHECK(called("int $melN = 3; fakeCmd -$melN -(1+1) !$melN;") == "[-3,-2,0] {}");
    CHECK(called("fakeCmd `size \"abc\"` `substring \"hello\" 1 2`;") == "[3,\"he\"] {}");
    CHECK(called("fakeCmd `fakeCmd ($melO + `size \"ab\"`)`;") == "[\"result\"] {}");
    CHECK(called("string $melL[] = {\"p\",\"q\"}; fakeCmd $melL x;") == "[\"p\",\"q\",\"x\"] {}");
    CHECK(called("fakeCmd $melL[1] $melL[`size $melL` - 2];") == "[\"q\",\"p\"] {}");
    CHECK(called("fakeCmd <<1,2,3>>;") == "[1.0,2.0,3.0] {}");
    CHECK(called("vector $melV3 = <<1,2,3>>; fakeCmd $melV3.x ($melV3.y);") == "[1.0,2.0] {}");
    CHECK(called("fakeCmd {\"m\",\"n\"};") == "[\"m\",\"n\"] {}");
    CHECK(called("fakeCmd (string)5;") == "[\"5\"] {}");
    CHECK(called("fakeCmd\n  a // one\n  /* two */ b\n;") == "[\"a\",\"b\"] {}");
    CHECK(called("string $melNone[]; fakeCmd $melNone;") == "[] {}");
    CHECK(called("if (1) fakeCmd a; else fakeCmd b;") == "[\"a\"] {}");
    CHECK(called("{ fakeCmd a }") == "[\"a\"] {}");
}

TEST_CASE("flags")
{
    CHECK(called("fakeCmd -n foo obj;") == "[\"obj\"] {\"name\":\"foo\"}");
    CHECK(called("fakeCmd -name \"a b\" -d 3 obj;") == "[\"obj\"] {\"depth\":3,\"name\":\"a b\"}");
    CHECK(called("fakeCmd -n 5;") == "[] {\"name\":\"5\"}");
    CHECK(called("fakeCmd -n 1.0;") == "[] {\"name\":\"1\"}");
    CHECK(called("fakeCmd -n on;") == "[] {\"name\":\"on\"}");
    CHECK(called("fakeCmd -n ($melO + \"_x\");") == "[] {\"name\":\"obj_x\"}");
    CHECK(called("fakeCmd -n \"-notAFlag\";") == "[] {\"name\":\"-notAFlag\"}");
    CHECK(called("fakeCmd -d on;") == "[] {\"depth\":1}");
    CHECK(called("fakeCmd -w 1;") == "[] {\"width\":1.0}");
    CHECK(called("fakeCmd -t 1 2 3 obj;") == "[\"obj\"] {\"translation\":[1.0,2.0,3.0]}");
    CHECK(called("float $melT[] = {1,2,3}; fakeCmd -t $melT[0] $melT[1] $melT[2] obj;") == "[\"obj\"] {\"translation\":[1.0,2.0,3.0]}");
    CHECK(called("fakeCmd -t ($melT[0]) -1 ($melV3.z) obj;") == "[\"obj\"] {\"translation\":[1.0,-1.0,3.0]}");
    CHECK(called("fakeCmd -p 0 0 0 -p 1 2 3;") == "[] {\"point\":[[0.0,0.0,0.0],[1.0,2.0,3.0]]}");
    CHECK(called("fakeCmd -p 1 2 3;") == "[] {\"point\":[[1.0,2.0,3.0]]}");
    CHECK(called("fakeCmd -pr 1 \"a\";") == "[] {\"pair\":[1,\"a\"]}");
    CHECK(called("fakeCmd -prs 1 left -prs 2 right;") == "[] {\"pairs\":[[1,\"left\"],[2,\"right\"]]}");
    CHECK(called("fakeCmd -it a -it b;") == "[] {\"item\":[\"a\",\"b\"]}");
    CHECK(called("fakeCmd -it a;") == "[] {\"item\":[\"a\"]}");
    CHECK(called("fakeCmd -tm 1:10 -tm 1:10;") == "[] {\"time\":[1.0,10.0]}");
    CHECK(called("fakeCmd -tm 5;") == "[] {\"time\":[5,5]}");
    CHECK(called("fakeCmd -tm \"1:\";") == "[] {\"time\":[1.0,null]}");
    CHECK(called("fakeCmd -ts 1 -ts \"5:6\";") == "[] {\"times\":[[1,1],[5.0,6.0]]}");
    CHECK(called("fakeCmd -vs {1,2,3} obj;") == "[\"obj\"] {\"values\":[1,2,3]}");
    CHECK(called("fakeCmd -a 1.5 -a 2;") == "[] {\"any\":2}");
    CHECK(called("fakeCmd - d 3 - 2 obj;") == "[-2,\"obj\"] {\"depth\":3}");
    CHECK(failure("fakeCmd -t 1 2;") == "Flag '-translation' of fakeCmd must be passed 3 arguments.");
    CHECK(failure("fakeCmd -n -d 2;") == "Flag '-name' of fakeCmd must be passed 1 argument.");
    CHECK(failure("fakeCmd -bogus;") == "unsupported cmds.fakeCmd: flag 'bogus'");
    CHECK(mc::unsupportedLog()["cmds.fakeCmd: flag 'bogus'"] >= 1);
}

TEST_CASE("bool flags take a value when one follows")
{
    CHECK(called("fakeCmd -v on obj;") == "[\"obj\"] {\"visible\":true}");
    CHECK(called("fakeCmd -v false obj;") == "[\"obj\"] {\"visible\":false}");
    CHECK(called("fakeCmd -v 0 obj;") == "[\"obj\"] {\"visible\":false}");
    CHECK(called("fakeCmd -v 1 obj;") == "[\"obj\"] {\"visible\":true}");
    CHECK(called("fakeCmd -v (1==2) obj;") == "[\"obj\"] {\"visible\":false}");
    CHECK(called("fakeCmd -r obj;") == "[\"obj\"] {\"relative\":true}");
    CHECK(called("fakeCmd -r -v off;") == "[] {\"relative\":true,\"visible\":false}");
    CHECK(called("fakeCmd -r -t 0 0 1 obj;") == "[\"obj\"] {\"relative\":true,\"translation\":[0.0,0.0,1.0]}");
    CHECK(called("move -r 1 0 0 obj;") == "[1,0,0,\"obj\"] {\"relative\":true}");
    CHECK(called("move -r -ws 0 1 0;") == "[0,1,0] {\"relative\":true,\"worldSpace\":true}");
}

TEST_CASE("query mode flags take no value")
{
    CHECK(called("fakeCmd -q -t obj;") == "[\"obj\"] {\"translation\":true}");
    CHECK(lastCall()["mode"] == "q");
    CHECK(called("fakeCmd -t -q -r obj;") == "[\"obj\"] {\"relative\":true,\"translation\":true}");
    CHECK(called("fakeCmd -query -d -n obj;") == "[\"obj\"] {\"depth\":true,\"name\":true}");
    CHECK(called("fakeCmd -q -nd foo -d;") == "[] {\"depth\":true,\"node\":\"foo\"}");
    CHECK(called("fakeCmd -e -d 4 obj;") == "[\"obj\"] {\"depth\":4}");
    CHECK(lastCall()["mode"] == "e");
    CHECK(called("fakeCmd -edit -v off obj;") == "[\"obj\"] {\"visible\":false}");
}

TEST_CASE("function syntax flags are strings")
{
    CHECK(called("fakeCmd(\"-n\", \"foo\", \"obj\");") == "[\"obj\"] {\"name\":\"foo\"}");
    CHECK(called("fakeCmd(\"-q\", \"-t\", \"obj\");") == "[\"obj\"] {\"translation\":true}");
    CHECK(called("string $melF = \"-d\"; fakeCmd $melF 2;") == "[] {\"depth\":2}");
    CHECK(called("fakeCmd(\"-v\", 0);") == "[] {\"visible\":false}");
    CHECK(called("fakeCmd \"-unknown\";") == "[\"-unknown\"] {}");
    CHECK(called("string $melArgs[] = {\"-d\", \"7\", \"obj\"}; fakeCmd $melArgs;") == "[\"obj\"] {\"depth\":7}");
}

TEST_CASE("scripts pass as they are, and running() tells them from Python's")
{
    CHECK(called("fakeCmd -c \"print hi\";") == "[] {\"command\":\"print hi\"}");
    CHECK(lastCall()["mel"] == true);
    mc::execute("fakeCmd", json::array(), json::object());
    CHECK(lastCall()["mel"] == false);
}

TEST_CASE("results")
{
    registerFakes();
    CHECK(run("fakeCmd;") == "\"result\"");
    CHECK(value("string $s = `fakeCmd a`;", "$s", "string") == "\"result\"");
    CHECK(value("string $s[] = `fakeList`;", "$s", "string[]") == "[\"a\",\"b\",\"c\"]");
    CHECK(value("string $s[] = fakeList();", "size($s)", "int") == "3");
    CHECK(value("string $s[] = `fakeList`; string $t = $s[1];", "$t", "string") == "\"b\"");
    CHECK(value("", "`fakeTuple`", "float[]") == "[1.0,2.0,3.0]");
    CHECK(value("vector $v = `fakeTuple`;", "$v", "vector") == "{\"__tuple__\":[1.0,2.0,3.0]}");
    CHECK(value("$a = `fakeInts`;", "$a", "int[]") == "[1,2,1]");
    CHECK(value("string $s[] = `fakeNull`;", "size($s)", "int") == "0");
    CHECK(value("string $s[] = {\"x\"}; $s = `fakeEmpty`;", "size($s)", "int") == "0");
    CHECK(value("$s = `fakeNull`;", "size($s)", "int") == "0");
    CHECK(value("string $s[] = `fakeCmd`;", "$s", "string[]") == "[\"result\"]");
    CHECK(value("int $n; for ($s in `fakeList`) $n++;", "$n", "int") == "3");
    CHECK(value("", "size(`fakeList`)", "int") == "3");
    CHECK(value("string $s = `fakeCmd` + \"_x\";", "$s", "string") == "\"result_x\"");
    CHECK(value("string $a[]; $a[size($a)] = `fakeCmd`;", "$a[0]", "string") == "\"result\"");
    CHECK(value("", "`fakeList`[1]", "string") == "\"b\"");
    CHECK(run("firstParentOf x;") == "\"grp\"");
}

TEST_CASE("unknown commands")
{
    CHECK(failure("noSuchCommand;") == "unsupported mel: noSuchCommand");
    CHECK(failure("noSuchCommand(1, 2);") == "unsupported mel: noSuchCommand");
    CHECK(failure("$melX = `noSuchCommand -q`;") == "unsupported mel: noSuchCommand");
    CHECK(failure("system(\"dir\");") == "unsupported mel: system");
    CHECK(failure("exec \"notepad\";") == "unsupported mel: exec");
    CHECK(failure("getFileList -bad;") == "unsupported mel: getFileList: flag 'bad'");
}

TEST_CASE("catch")
{
    registerFakes();
    Capture c;
    CHECK(run("catch(1 + 1);") == "0");
    CHECK(run("catch(`fakeFail`);") == "1");
    CHECK(c.errors == "No object matches name: x\n");
    CHECK(run("catchQuiet(`fakeFail`);") == "1");
    CHECK(run("catch `fakeFail`;") == "1");
    CHECK(run("catchQuiet(fakeFail());") == "1");
    CHECK(run("catchQuiet(eval(\"$x = ;\"));") == "1");
    CHECK(run("catchQuiet(`noSuchCommand`);") == "1");
    CHECK(run("catchQuiet($melCaught = 1 / 0);") == "1");
    CHECK(run("if (catchQuiet(`fakeFail`)) print \"no\"; 7;") == "7");
    CHECK(run("`catchQuiet(fakeFail())`;") == "1");
    CHECK(value("int $r = catch(`error \"x\"`) + 1;", "$r", "int") == "2");
    CHECK(value("string $s = \"old\"; catchQuiet($s = `fakeFail`);", "$s", "string") == "\"old\"");
    // The line of an error caught earlier is not the line of the next.
    try
    {
        mel::eval("catchQuiet(`fakeFail`);\n\n1/0;");
        FAIL("no error");
    }
    catch (const mel::Error& e)
    {
        CHECK(e.line == 3);
    }
}

TEST_CASE("error, warning and trace")
{
    Capture c;
    CHECK(failure("error \"bad thing\";") == "bad thing");
    CHECK(failure("error -n \"bad\";") == "bad");
    CHECK(failure("error -showLineNumber true (\"a\" + 1);") == "a1");
    run("warning \"careful\";");
    run("warning -n (\"care\" + \"ful\");");
    CHECK(c.warnings == "careful\ncareful\n");
    run("trace \"here\";");
    CHECK(c.traces == "here\n");
    run("print \"partial\"; warning \"w\";");
    CHECK(c.printed == "partial\n");
}

TEST_CASE("speed")
{
    registerFakes();
    using Clock = std::chrono::steady_clock;
    const auto begin = Clock::now();
    mel::eval("global proc melLoop() { for ($i = 0; $i < 20000; $i++) fakeCmd -n (\"n\" + $i) -t 1 2 3 obj; } melLoop;");
    for (int i = 0; i < 10000; ++i)
        mel::eval("fakeCmd -d 1 obj;");
    const double seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    MESSAGE("30000 commands in " << seconds << " s");
    CHECK(seconds < 10.0);
}
}
