#include "MelTest.h"

#include <cstdlib>
#include <iterator>

using namespace meltest;

TEST_SUITE("mel language")
{
TEST_CASE("literals")
{
    CHECK(run("1;") == "1");
    CHECK(run("0xFF;") == "255");
    CHECK(run("1.5;") == "1.5");
    CHECK(run(".5;") == "0.5");
    CHECK(run("2.;") == "2.0");
    CHECK(run("1e-3;") == "0.001");
    CHECK(run("\"a\\tb\\n\\\"c\\\\\";") == "\"a\\tb\\n\\\"c\\\\\"");
    CHECK(run("\"one \\\ntwo\";") == "\"one two\"");
    CHECK(run("true;") == "1");
    CHECK(run("$melLit = off;") == "0");
    CHECK(run("<<1, 2, 3>>;") == "{\"__tuple__\":[1.0,2.0,3.0]}");
    CHECK(run("$melArr = {1, 2};") == "[1,2]");
    CHECK(run("$melArrF = {1, 2.5};") == "[1.0,2.5]");
    CHECK(run("$melArrS = {1, \"a\"};") == "[\"1\",\"a\"]");
    CHECK(run("$melArrV = {<<1,0,0>>};") == "[{\"__tuple__\":[1.0,0.0,0.0]}]");
    CHECK(run("$melArrE = {};") == "[]");
    CHECK(run("<<1, 2; 3, 4>>;") == "[1.0,2.0,3.0,4.0]");
    CHECK(run("") == "null");
}

TEST_CASE("comments and white space")
{
    CHECK(run("// one\n1 /* two */ + // three\n 2; // end") == "3");
    CHECK(run("/* a\nb */") == "null");
    CHECK(run("print /* x */ \"\" // y\n;1") == "1");
    CHECK(failure("/* open") == "Unterminated comment.");
    CHECK(failure("\"open") == "Unterminated string.");
}

TEST_CASE("arithmetic and precedence")
{
    CHECK(run("1 + 2 * 3;") == "7");
    CHECK(run("(1 + 2) * 3;") == "9");
    CHECK(run("7 / 2;") == "3");
    CHECK(run("-7 / 2;") == "-3");
    CHECK(run("7 / 2.0;") == "3.5");
    CHECK(run("7 % 3;") == "1");
    CHECK(run("7.5 % 2;") == "1.5");
    CHECK(run("2 ^ 3;") == "8.0");
    CHECK(run("10 - 2 - 3;") == "5");
    CHECK(run("- 3 + 1;") == "-2");
    CHECK(run("1 - -1;") == "2");
    CHECK(run("2147483647 + 1;") == "-2147483648");
    CHECK(run("1 < 2 && 2 < 3;") == "1");
    CHECK(run("1 || 0 && 0;") == "1");
    CHECK(run("!1 || 1;") == "1");
    CHECK(run("1 == 1.0;") == "1");
    CHECK(run("3 > 2 == 1;") == "1");
    CHECK(run("1 ? 2 : 3;") == "2");
    CHECK(run("0 ? 1 : 0 ? 2 : 3;") == "3");
    CHECK(failure("1 / 0;") == "Division by zero.");
    CHECK(failure("1.0 / 0.0;") == "Division by zero.");
    CHECK(failure("1 % 0;") == "Modulus by zero.");
}

TEST_CASE("vectors and matrices")
{
    CHECK(run("<<1,2,3>> + <<1,1,1>>;") == "{\"__tuple__\":[2.0,3.0,4.0]}");
    CHECK(run("<<1,2,3>> * 2;") == "{\"__tuple__\":[2.0,4.0,6.0]}");
    CHECK(run("2 * <<1,2,3>>;") == "{\"__tuple__\":[2.0,4.0,6.0]}");
    CHECK(run("<<1,2,3>> * <<4,5,6>>;") == "32.0");
    CHECK(run("<<1,0,0>> ^ <<0,1,0>>;") == "{\"__tuple__\":[0.0,0.0,1.0]}");
    CHECK(run("-<<1,2,3>>;") == "{\"__tuple__\":[-1.0,-2.0,-3.0]}");
    CHECK(run("<<1,2,3>> == <<1,2,3>>;") == "1");
    CHECK(run("<<1,2,3>>==<<1,2,4>>;") == "0");
    CHECK(value("vector $v = <<1,2,3>>;", "$v.x + $v.y * $v.z", "float") == "7.0");
    CHECK(value("vector $v = <<1,2,3>>;", "($v.z)", "float") == "3.0");
    CHECK(value("vector $v[] = {<<1,2,3>>, <<4,5,6>>}; $f = $v[1].y;", "$f", "float") == "5.0");
    CHECK(value("vector $v = <<1,2,3>>; $v.y = 9;", "$v", "vector") == "{\"__tuple__\":[1.0,9.0,3.0]}");
    CHECK(value("matrix $m[2][3]; $m[1][2] = 4; $m[0][0] = 1;", "$m[1][2] + $m[0][0] + $m[0][1]", "float") == "5.0");
    CHECK(value("matrix $a[2][2] = <<1,2;3,4>>; matrix $b[2][2] = <<0,1;1,0>>; matrix $c[2][2] = $a * $b;", "$c[0][0] * 10 + $c[1][1]", "float") == "23.0");
    CHECK(failure("global proc melMatrixRange() { matrix $m[2][2]; $m[2][0] = 1; } melMatrixRange;") == "Matrix element [2][0] is out of range.");
    CHECK(failure("global proc melScalarAxis() { int $i = 1; print ($i.x); } melScalarAxis;") == "A value of type int has no x, y or z.");
}

TEST_CASE("conversions")
{
    Capture c;
    CHECK(value("int $i = 3.99;", "$i", "int") == "3");
    CHECK(value("int $i = -3.99;", "$i", "int") == "-3");
    CHECK(value("float $f = 3;", "$f", "float") == "3.0");
    CHECK(value("string $s = 3.5;", "$s", "string") == "\"3.5\"");
    CHECK(value("string $s = 2;", "$s", "string") == "\"2\"");
    CHECK(value("string $s = <<1,2.5,3>>;", "$s", "string") == "\"1 2.5 3\"");
    CHECK(value("int $i = \"42\";", "$i", "int") == "42");
    CHECK(value("float $f = \" 4.5 \";", "$f", "float") == "4.5");
    CHECK(c.warnings.empty());
    CHECK(value("int $i = \"12abc\";", "$i", "int") == "12");
    CHECK(c.warnings == "Converting string \"12abc\" to an int value of 12.\n");
    CHECK(value("float $f = <<3,4,0>>;", "$f", "float") == "5.0");
    CHECK(value("vector $v = 2;", "$v", "vector") == "{\"__tuple__\":[2.0,2.0,2.0]}");
    CHECK(value("float $a[] = <<1,2,3>>;", "$a", "float[]") == "[1.0,2.0,3.0]");
    CHECK(value("float $a[] = {1.0,2.0,3.0}; vector $v = $a;", "$v", "vector") == "{\"__tuple__\":[1.0,2.0,3.0]}");
    CHECK(value("int $i[] = {1,2}; float $f[] = $i;", "$f", "float[]") == "[1.0,2.0]");
    CHECK(run("(int)2.7;") == "2");
    CHECK(run("(string)2.5 + 1;") == "\"2.51\"");
    CHECK(run("int(2.7) + float(1);") == "3.0");
    CHECK(run("string(1 + 1) + \"x\";") == "\"2x\"");
    CHECK(run("\"a\" + 1 + 2;") == "\"a12\"");
    CHECK(run("1 + 2 + \"a\";") == "\"3a\"");
    CHECK(run("\"a\" + 0.1;") == "\"a0.1\"");
    CHECK(run("\"1\" == 1;") == "1");
    CHECK(run("\"abc\" < \"abd\";") == "1");
    CHECK(run("\"5\" * 2;") == "10");
    CHECK(failure("string $melConv[] = {\"a\",\"b\"}; string $melConvS = $melConv;") == "Cannot convert data of type string[] to type string.");
}

TEST_CASE("printing")
{
    const auto printed = [](const std::string& source) {
        Capture c;
        mel::eval(source);
        return c.printed;
    };
    CHECK(printed("print \"a\\n\";") == "a\n");
    CHECK(printed("print 1; print \" \"; print 2.0;") == "1 2\n");
    CHECK(printed("print (1.0/3);") == "0.3333333333\n");
    CHECK(printed("print 1e9;") == "1000000000\n");
    CHECK(printed("print 1e20;") == "1e+20\n");
    CHECK(printed("print 0.00001;") == "1e-05\n");
    CHECK(printed("print 100000.5;") == "100000.5\n");
    CHECK(printed("print -0.25;") == "-0.25\n");
    CHECK(printed("print <<1,2.5,3>>;") == "1 2.5 3\n");
    CHECK(printed("print {\"a\",\"b\"};") == "a\nb\n");
    CHECK(printed("print({1.5,2.0});") == "1.5\n2\n");
    CHECK(printed("print <<1,2;3,4>>;") == "1 2\n3 4\n");
    CHECK(printed("print hello;") == "hello\n");
    CHECK(printed("print (\"a\" + \"b\" + \"\\n\");") == "ab\n");
}

TEST_CASE("assignment and increments")
{
    CHECK(value("int $i = 1; $i += 2; $i *= 5; $i -= 1; $i /= 2;", "$i", "int") == "7");
    CHECK(value("int $i = 7; $i %= 4;", "$i", "int") == "3");
    CHECK(value("float $f = 2; $f ^= 3;", "$f", "float") == "8.0");
    CHECK(value("string $s = \"a\"; $s += \"b\"; $s += 1;", "$s", "string") == "\"ab1\"");
    CHECK(value("int $i = 1; int $j = $i++; int $k = ++$i;", "$i * 100 + $j * 10 + $k", "int") == "313");
    CHECK(value("int $i = 3; int $j = $i--; int $k = --$i;", "$i * 100 + $j * 10 + $k", "int") == "131");
    CHECK(value("int $a, $b; $a = $b = 4;", "$a + $b", "int") == "8");
    CHECK(value("int $a[]; int $i = 0; $a[$i++] = 5; $a[$i++] += 6;", "$a", "int[]") == "[5,6]");
    CHECK(value("int $a[] = {1,2}; $a[1]++; ++$a[0];", "$a", "int[]") == "[2,3]");
    CHECK(value("int $x = 5; $x = $x - 1;", "$x", "int") == "4");
    CHECK(value("int $x = 5; int $y = $x -1;", "$y", "int") == "4");
}

TEST_CASE("arrays")
{
    CHECK(value("int $a[];", "size($a)", "int") == "0");
    CHECK(value("int $a[4];", "size($a)", "int") == "4");
    CHECK(value("string $a[]; $a[2] = \"c\";", "$a", "string[]") == "[\"\",\"\",\"c\"]");
    CHECK(value("string $a[]; $a[size($a)] = \"x\"; $a[`size $a`] = \"y\";", "$a", "string[]") == "[\"x\",\"y\"]");
    CHECK(value("int $a[] = {1};", "$a[5]", "int") == "0");
    CHECK(value("int $a[] = {1}; int $n = $a[5];", "size($a)", "int") == "1");
    CHECK(value("string $a[]; string $s = $a[0];", "$s == \"\"", "int") == "1");
    CHECK(value("int $a[] = {1,2}; int $b[] = $a; $b[0] = 9;", "$a[0]", "int") == "1");
    CHECK(value("$a = {1,2}; $b = $a; $b[0] = 9;", "$a[0]", "int") == "1");
    CHECK(value("$a[1] = \"x\";", "$a", "string[]") == "[\"\",\"x\"]");
    CHECK(value("int $a[] = {3,1}; clear $a;", "size($a)", "int") == "0");
    CHECK(value("int $a[] = {3,1}; clear($a);", "size($a)", "int") == "0");
    CHECK(value("int $a[]; $a[0] = 2.9;", "$a[0]", "int") == "2");
    CHECK(value("string $a[] = {\"a\", \"b\", };", "size($a)", "int") == "2");
    CHECK(failure("global proc melNegIndex() { int $a[]; $a[-1] = 1; } melNegIndex;") == "Array index -1 is negative.");
    CHECK(failure("int $melNotArray = 1; print $melNotArray[0];") == "Cannot index a value of type int.");
}

TEST_CASE("if and else")
{
    CHECK(value("int $r; if (1) $r = 1; else $r = 2;", "$r", "int") == "1");
    CHECK(value("int $r; if (0) { $r = 1; } else if (1) { $r = 2; } else { $r = 3; }", "$r", "int") == "2");
    CHECK(value("int $r; if (0) if (1) $r = 1; else $r = 2;", "$r", "int") == "0");
    CHECK(value("int $r; string $s = \"x\"; if ($s != \"\" && size($s) > 0) $r = 1;", "$r", "int") == "1");
    CHECK(value("int $r; if (`size \"abc\"`) $r = 1;", "$r", "int") == "1");
    CHECK(value("int $r; if (!`size \"\"`) $r = 1;", "$r", "int") == "1");
}

TEST_CASE("loops")
{
    CHECK(value("int $s; for ($i = 0; $i < 5; $i++) $s += $i;", "$s", "int") == "10");
    CHECK(value("int $s; for (int $i = 0; $i < 5; ++$i) { $s += $i; }", "$s", "int") == "10");
    CHECK(value("int $s; int $i, $j; for ($i = 0, $j = 10; $i < $j; $i++, $j--) $s++;", "$s", "int") == "5");
    CHECK(value("int $i; for (;;) { if ($i > 3) break; $i++; }", "$i", "int") == "4");
    CHECK(value("int $s; for ($i = 0; $i < 6; $i++) { if ($i % 2) continue; $s += $i; }", "$s", "int") == "6");
    CHECK(value("string $r; for ($s in {\"a\",\"b\"}) $r += $s;", "$r", "string") == "\"ab\"");
    CHECK(value("string $r; string $l[] = {\"a\",\"b\"}; string $s; for ($s in $l) { $r += $s + \",\"; }", "$r", "string") == "\"a,b,\"");
    CHECK(value("string $r; for (string $s in `stringToStringArray \"a b\" \" \"`) $r = $r + $s;", "$r", "string") == "\"ab\"");
    CHECK(value("int $n; string $e[]; for ($s in $e) $n++;", "$n", "int") == "0");
    CHECK(value("int $a[] = {1,2,3}; int $n; for ($x in $a) { $a[size($a)] = $x; $n++; }", "$n", "int") == "3");
    CHECK(value("int $i = 5; while ($i > 2) $i--;", "$i", "int") == "2");
    CHECK(value("int $i; while (true) { $i++; if ($i == 3) break; }", "$i", "int") == "3");
    CHECK(value("int $i; do { $i++; } while ($i < 3);", "$i", "int") == "3");
    CHECK(value("int $i = 9; do $i++; while ($i < 3);", "$i", "int") == "10");
    CHECK(value("int $n; for ($i = 0; $i < 3; $i++) for ($j = 0; $j < 3; $j++) { if ($j == 1) break; $n++; }", "$n", "int") == "3");
    CHECK(value("for ($i = 0; $i < 3; $i++) ;", "$i", "int") == "3");
    CHECK(value("for ($i = 0; $i < 10; $i++) { return $i + 5; }", "1", "int") == "5");
    CHECK(value("int $n; for ($i = 0; $i < 3; $i++) { string $a[]; $a[size($a)] = \"x\"; $n += size($a); }", "$n", "int") == "3");
}

TEST_CASE("switch")
{
    const auto pick = [](const std::string& v) {
        return value("string $r; switch (" + v + ") { case 1: $r += \"one\"; break; case 2: $r += \"two\"; case 3: $r += \"three\"; break; default: $r = \"other\"; }",
                     "$r", "string");
    };
    CHECK(pick("1") == "\"one\"");
    CHECK(pick("2") == "\"twothree\"");
    CHECK(pick("3") == "\"three\"");
    CHECK(pick("8") == "\"other\"");
    const auto word = [](const std::string& v) {
        return value("int $r; switch (" + v + ") { case \"a\": case \"b\": $r = 1; break; default: { $r = 2; break; } case (\"c\" + \"d\"): $r = 3; }", "$r", "int");
    };
    CHECK(word("\"a\"") == "1");
    CHECK(word("\"b\"") == "1");
    CHECK(word("\"cd\"") == "3");
    CHECK(word("\"z\"") == "2");
    CHECK(value("int $n; for ($i = 0; $i < 4; $i++) { switch ($i) { case 1: continue; } $n++; }", "$n", "int") == "3");
    CHECK(value("switch (2) { case 2: return 7; }", "0", "int") == "7");
    CHECK(value("int $r = 1; switch (5) { case 2: $r = 7; }", "$r", "int") == "1");
}

TEST_CASE("scopes")
{
    CHECK(value("int $x = 1; { int $x = 2; }", "$x", "int") == "1");
    CHECK(value("int $x = 1; { $x = 2; }", "$x", "int") == "2");
    CHECK(value("int $x = 1; { int $x = $x + 4; }", "$x", "int") == "1");
    CHECK(value("if (1) $y = 3;", "$y", "int") == "3");
    CHECK(failure("global proc melInner() { if (1) { $y = 3; } print $y; } melInner;") == "\"$y\" is an undeclared variable.");
    CHECK(failure("print $melNobodyDeclared;") == "\"$melNobodyDeclared\" is an undeclared variable.");

    run("int $melTop = 5;");
    CHECK(run("$melTop;") == "5");
    CHECK(run("{ $melTop = 6; }") == "null");
    CHECK(run("$melTop;") == "6");
    CHECK(failure("global proc melNoGlobal() { print $melTop; } melNoGlobal;") == "\"$melTop\" is an undeclared variable.");
    CHECK(run("global proc int melGlobal() { global int $melTop; return $melTop; } melGlobal;") == "6");
    run("{ int $melBlockOnly = 1; $melBlockToo = 2; }");
    CHECK(failure("print $melBlockOnly;") == "\"$melBlockOnly\" is an undeclared variable.");
    CHECK(failure("print $melBlockToo;") == "\"$melBlockToo\" is an undeclared variable.");
    CHECK(failure("string $melTop;") == "Invalid redeclaration of variable \"$melTop\" as a different type.");
    CHECK(failure("global proc melRedeclare() { int $a; string $a; }") == "Invalid redeclaration of variable \"$a\" as a different type.");

    run("string $melKeep[]; $melKeep[0] = \"x\";");
    CHECK(run("string $melKeep[]; size($melKeep);") == "1");

    run("global proc melInit() { global int $melCount = 10; $melCount++; } melInit; melInit;");
    CHECK(run("$melCount;") == "12");
    run("global string $melApi[];");
    mel::setGlobal("melApi", json::array({"a", "b"}));
    CHECK(run("$melApi[1];") == "\"b\"");
    CHECK(mel::global("melApi").dump() == "[\"a\",\"b\"]");
    CHECK(mel::global("melNever").is_null());

    // A proc's locals are its own at each depth of recursion.
    CHECK(run("global proc int melFact(int $n) { if ($n < 2) return 1; int $rest = melFact($n - 1); return $n * $rest; } melFact(6);") == "720");
}

TEST_CASE("implicit declaration takes the first value's type")
{
    CHECK(value("$i = 1; $i = 2.7;", "$i", "int") == "2");
    CHECK(value("$f = 1.5; $f = 2;", "$f", "float") == "2.0");
    CHECK(value("$s = \"a\"; $s = 5;", "$s", "string") == "\"5\"");
    CHECK(value("$v = <<1,2,3>>; $v += <<1,1,1>>;", "$v", "vector") == "{\"__tuple__\":[2.0,3.0,4.0]}");
}

TEST_CASE("value of a script")
{
    CHECK(run("$melV = 3") == "3");
    CHECK(run("int $melW = 4;") == "4");
    CHECK(run("1; if (1) 2;") == "null");
    CHECK(run("5; global proc melNop() {}") == "5");
    CHECK(run("melNop;") == "null");
    CHECK(run("string $melTmp[] = {\"a\"}; $melTmp;") == "[\"a\"]");
}

TEST_CASE("syntax errors")
{
    CHECK(failure("int $a = ;") == "Syntax error near \";\".");
    CHECK(failure("if (1 { }") == "Syntax error near \"{ }\".");
    CHECK(failure("{ 1;") == "Missing } for this block.");
    CHECK(failure("print `size \"a\";") == "Unterminated backtick.");
    CHECK(failure("1 = 2;") == "Syntax error near \" 2;\".");
    CHECK(failure("print (1;") == "Unbalanced parenthesis.");
    CHECK_FALSE(failure("}").empty());
    CHECK_FALSE(failure(")").empty());
    CHECK_FALSE(failure("else 1;").empty());
    CHECK_FALSE(failure("print a, b;").empty());
    std::string deep;
    for (int i = 0; i < 200000; ++i)
        deep += "(";
    CHECK(failure("$x = " + deep) == "The script is nested too deeply.");
}

TEST_CASE("every .mel under LILA_MEL_CORPUS parses")
{
    const char* root = std::getenv("LILA_MEL_CORPUS");
    if (!root || !*root)
        return;
    int files = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
    {
        if (entry.path().extension() != ".mel")
            continue;
        ++files;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        try
        {
            mel::check(source.starts_with("\xEF\xBB\xBF") ? source.substr(3) : source, entry.path().generic_string());
        }
        catch (const mel::Error& e)
        {
            CHECK_MESSAGE(false, e.file << ":" << e.line << ": " << e.message);
        }
    }
    MESSAGE(files << " files");
}

TEST_CASE("errors carry the file and the line")
{
    try
    {
        mel::eval("int $melLine = 1;\n\nglobal proc melThrow()\n{\n    int $a = 1;\n    $a = $a /\n 0;\n}\nmelThrow;\n", "X:/some/tool.mel");
        FAIL("no error");
    }
    catch (const mel::Error& e)
    {
        CHECK(e.file == "X:/some/tool.mel");
        CHECK(e.line == 6);
        CHECK(e.message == "Division by zero.");
        CHECK(std::string(e.what()) == "Error occurred during execution of MEL script\nfile: X:/some/tool.mel line 6: Division by zero.");
    }
    try
    {
        mel::eval("1;\n2;\n$x = ;", "X:/some/bad.mel");
        FAIL("no error");
    }
    catch (const mel::Error& e)
    {
        CHECK(e.line == 3);
    }
    try
    {
        mel::eval("\nerror \"boom\";");
        FAIL("no error");
    }
    catch (const mel::Error& e)
    {
        CHECK(std::string(e.what()) == "Error occurred during execution of MEL script\nline 2: boom");
    }
    try
    {
        mel::eval("1;\nnoSuchThing -a b;", "X:/some/tool.mel");
        FAIL("no error");
    }
    catch (const mc::Unsupported& e)
    {
        CHECK(e.missing == "mel: noSuchThing");
        CHECK(std::string(e.what()).find("(X:/some/tool.mel line 2)") != std::string::npos);
    }
}
}
