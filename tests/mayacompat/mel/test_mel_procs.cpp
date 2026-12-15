#include "MelTest.h"

using namespace meltest;

TEST_SUITE("mel procs")
{
TEST_CASE("declaring and calling")
{
    CHECK(run("global proc int melAdd(int $a, int $b) { return $a + $b; } melAdd(1, 2);") == "3");
    CHECK(run("melAdd 1 2;") == "3");
    CHECK(run("`melAdd 1 2`;") == "3");
    CHECK(run("`melAdd(1, 2)`;") == "3");
    CHECK(run("melAdd(melAdd(1, 2), `melAdd 3 4`);") == "10");
    CHECK(run("melAdd (1 + 1) (2 * 3);") == "8");
    CHECK(run("melAdd 1.9 \"4\";") == "5");
    CHECK(run("global proc string melWord(string $s) { return $s; } melWord foo;") == "\"foo\"");
    CHECK(run("melWord pCube1.tx;") == "\"pCube1.tx\"");
    CHECK(run("melWord -flag;") == "\"-flag\"");
    CHECK(run("global proc float melHalf(float $f) { return $f / 2; } melHalf 3;") == "1.5");
    CHECK(run("global proc int melTruncates() { return 2.9; } melTruncates;") == "2");
    CHECK(run("global proc int melNoReturn() { } melNoReturn;") == "0");
    CHECK(run("global proc string[] melNames() { return {\"a\", \"b\"}; } melNames;") == "[\"a\",\"b\"]");
    CHECK(run("global proc melNothing() { return; } melNothing;") == "null");
    CHECK(run("global proc vector melVec() { return <<1,2,3>>; } melVec;") == "{\"__tuple__\":[1.0,2.0,3.0]}");
    CHECK(run("global proc int[] melEmptyInts() { } melEmptyInts;") == "[]");
    CHECK(failure("melAdd 1;") == "Wrong number of arguments on call to melAdd: 1 given, 2 expected.");
    CHECK(failure("melAdd(1, 2, 3);") == "Wrong number of arguments on call to melAdd: 3 given, 2 expected.");
    CHECK(run("global proc int melAdd(int $a, int $b) { return $a * 100 + $b; } melAdd(1, 2);") == "102");
    CHECK(run("global proc int melOn(int $i) { return $i; } melOn true;") == "1");
    CHECK(run("global proc int melLater() { return melDefinedAfter(); } global proc int melDefinedAfter() { return 4; } melLater;") == "4");
}

TEST_CASE("scalars by value, arrays by reference")
{
    run("global proc melChange(int $i, string $s, vector $v) { $i = 9; $s = \"z\"; $v = <<9,9,9>>; }");
    CHECK(value("int $i = 1; string $s = \"a\"; vector $v = <<1,2,3>>; melChange($i, $s, $v);", "$i + $s + $v", "string") == "\"1a1 2 3\"");
    run("global proc melPush(string $a[], string $s) { $a[size($a)] = $s; }");
    CHECK(value("string $a[]; melPush($a, \"x\"); melPush $a y;", "$a", "string[]") == "[\"x\",\"y\"]");
    run("global proc melReplace(int $a[]) { $a = {7, 8}; }");
    CHECK(value("int $a[] = {1}; melReplace($a);", "$a", "int[]") == "[7,8]");
    run("global proc melNested(string $a[]) { melPush($a, \"deep\"); }");
    CHECK(value("string $a[]; melNested $a;", "$a", "string[]") == "[\"deep\"]");
    run("global proc melFill(float $m[]) { $m[0] = 5; }");
    CHECK(value("float $a[2]; melFill($a);", "$a[0]", "float") == "5.0");
    run("global proc melClear(string $a[]) { clear $a; }");
    CHECK(value("string $a[] = {\"x\"}; melClear($a);", "size($a)", "int") == "0");
    run("global proc melMat(matrix $m) { $m[0][0] = 3; }");
    CHECK(value("matrix $m[2][2]; melMat($m);", "$m[0][0]", "float") == "3.0");
    // Returned arrays are the caller's own.
    run("global string $melShared[]; $melShared = {\"s\"}; global proc string[] melGetShared() { global string $melShared[]; return $melShared; }");
    CHECK(value("global string $melShared[]; string $a[] = melGetShared(); $a[0] = \"t\";", "$melShared[0]", "string") == "\"s\"");
    run("melPush(melGetShared(), \"u\");");
    CHECK(run("size($melShared);") == "1");
    CHECK(value("string $a[] = {\"k\"}; tokenize \"p q\" $a;", "$a", "string[]") == "[\"p\",\"q\"]");
}

TEST_CASE("local procs belong to their file")
{
    const Folder folder("local");
    folder.file("melLocalA.mel", "proc int melHelper() { return 1; }\nglobal proc int melPublicA() { return melHelper(); }\n");
    folder.file("melLocalB.mel", "proc int melHelper() { return 2; }\nglobal proc int melPublicB() { return melHelper(); }\n");
    mel::sourceFile(folder.path / "melLocalA.mel");
    mel::sourceFile(folder.path / "melLocalB.mel");
    CHECK(run("melPublicA;") == "1");
    CHECK(run("melPublicB;") == "2");
    CHECK(failure("melHelper;") == "unsupported mel: melHelper");
    CHECK(run("proc int melScratch() { return 5; } melScratch();") == "5");
    CHECK(failure("melScratch;") == "unsupported mel: melScratch");
}

TEST_CASE("recursion has an end")
{
    CHECK(failure("global proc melForever() { melForever; } melForever;") == "Too much recursion.");
    CHECK(failure("global proc melForever2() { if (1) { eval(\"melForever2\"); } } melForever2;") == "Too much recursion.");
    CHECK(run("global proc int melDepth(int $n) { return $n == 0 ? 0 : 1 + melDepth($n - 1); } melDepth(150);") == "150");
}

TEST_CASE("procs override the built-ins and can be redefined while running")
{
    CHECK(run("global proc string melSelf() { eval(\"global proc string melSelf() { return \\\"new\\\"; }\"); return \"old\"; } melSelf;") == "\"old\"");
    CHECK(run("melSelf;") == "\"new\"");
    CHECK(run("global proc string interToUI(string $s) { return \"mine\"; } interToUI(\"aB\");") == "\"mine\"");
}

TEST_CASE("eval")
{
    CHECK(run("eval \"1 + 2\";") == "3");
    CHECK(run("eval(\"1 + 2;\");") == "3");
    CHECK(run("eval (\"size \" + \"abc\");") == "3");
    CHECK(run("`eval \"size abcd\"`;") == "4");
    CHECK(value("int $x = 5; string $s[] = eval(\"stringToStringArray \\\"a b\\\" \\\" \\\"\");", "size($s)", "int") == "2");
    CHECK(failure("global proc melEvalScope() { int $hidden = 1; eval(\"print $hidden\"); } melEvalScope;") == "\"$hidden\" is an undeclared variable.");
    run("eval(\"$melFromEval = 3;\");");
    CHECK(run("$melFromEval;") == "3");
    Capture c;
    run("evalEcho \"print \\\"x\\\\n\\\"\";");
    CHECK(c.printed == "print \"x\\n\"\nx\n");
}

TEST_CASE("evalDeferred")
{
    run("int $melDeferred = 0;");
    run("evalDeferred \"$melDeferred = 1\"; $melDeferred = 5;");
    CHECK(run("$melDeferred;") == "1");
    std::vector<std::function<void()>> tasks;
    mel::setDeferHook([&](std::function<void()> t) { tasks.push_back(std::move(t)); });
    run("evalDeferred -lp (\"$melDeferred = \" + 9);");
    CHECK(run("$melDeferred;") == "1");
    REQUIRE(tasks.size() == 1);
    tasks[0]();
    CHECK(run("$melDeferred;") == "9");
    Capture c;
    run("evalDeferred \"error \\\"late\\\"\";");
    tasks.back()();
    CHECK(c.errors.find("late") != std::string::npos);
    mel::setDeferHook({});
}

TEST_CASE("python")
{
    CHECK_FALSE(failure("python(\"1\");").empty());
    std::string got;
    bool inMel = true;
    mel::setPythonHook([&](const std::string& source) -> json {
        got = source;
        inMel = mel::running();
        return json::array({"x", "y"});
    });
    CHECK(run("string $melPy[] = python(\"import a\", \"a.b()\"); $melPy[1];") == "\"y\"");
    CHECK(got == "import a\na.b()");
    CHECK_FALSE(inMel);
    CHECK_FALSE(mel::running());
    run("python \"one\";");
    CHECK(got == "one");
    mel::setPythonHook({});
}

TEST_CASE("source")
{
    const Folder folder("source");
    folder.file("path/melOnPath.mel", "\xEF\xBB\xBFglobal proc int melOnPathProc() { return 11; }\nsource \"melSibling\";\n");
    folder.file("path/melSibling.mel", "global proc int melSiblingProc() { return 12; }\r\nglobal int $melSourced = 4;\r\n");
    folder.file("other/melMain.mel", "source \"melNear.mel\";\nsource melNear2.mel;\nsource \"sub/melDeep.mel\";");
    folder.file("other/melNear.mel", "global proc int melNearProc() { return 21; }");
    folder.file("other/melNear2.mel", "global proc int melNear2Proc() { return 22; }");
    folder.file("other/sub/melDeep.mel", "source \"melDeeper\";");
    folder.file("other/sub/melDeeper.mel", "global proc int melDeeperProc() { return 23; }");
    folder.file("path/melAuto.mel", "global proc int melAuto(int $i) { return melAutoHelper($i); }\nproc int melAutoHelper(int $i) { return $i + 1; }\n");
    folder.file("path/melBroken.mel", "global proc melBroken()\n{\n    int $x = ;\n}\n");

    setEnv("MAYA_SCRIPT_PATH", "");
    CHECK(failure("source \"melOnPath.mel\";") == "Cannot find file \"melOnPath.mel\" for source statement.");
    setEnv("MAYA_SCRIPT_PATH", folder.str() + "/nowhere;" + folder.str() + "/path");
    run("source \"melOnPath.mel\";");
    CHECK(run("melOnPathProc() + melSiblingProc();") == "23");
    CHECK(run("$melSourced;") == "4");
    run("source \"" + folder.str() + "/other/melMain.mel\";");
    CHECK(run("melNearProc() + melNear2Proc() + melDeeperProc();") == "66");
    CHECK(run("exists melAuto;") == "1");
    CHECK(run("whatIs melAuto;").starts_with("\"Script found in: "));
    CHECK(run("melAuto(4);") == "5");
    CHECK(run("whatIs melAuto;").starts_with("\"Mel procedure found in: "));
    CHECK(run("eval(\"source \\\"melSibling\\\"; 1\");") == "1");
    try
    {
        mel::eval("melBroken;");
        FAIL("no error");
    }
    catch (const mel::Error& e)
    {
        CHECK(e.file.ends_with("melBroken.mel"));
        CHECK(e.line == 3);
    }
    setEnv("MAYA_SCRIPT_PATH", "");
    CHECK(failure("source \"melSibling\";") == "Cannot find file \"melSibling\" for source statement.");
}

TEST_CASE("exists and whatIs")
{
    registerFakes();
    CHECK(run("exists size;") == "1");
    CHECK(run("exists fakeCmd;") == "1");
    CHECK(run("exists(\"melNotThere\");") == "0");
    run("global proc melThere() {}");
    CHECK(run("`exists melThere`;") == "1");
    CHECK(run("whatIs melThere;") == "\"Mel procedure entered interactively.\"");
    CHECK(run("whatIs fakeCmd;") == "\"Command\"");
    CHECK(run("whatIs melNotThere;") == "\"Unknown\"");
    run("string $melWhat[];");
    CHECK(run("whatIs \"$melWhat\";") == "\"string[] variable\"");
    CHECK(mel::callable("melThere"));
    CHECK_FALSE(mel::callable("melNotThere"));
    CHECK(mel::builtins().size() > 100);
}
}
