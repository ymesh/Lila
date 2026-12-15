#include "MelTest.h"

#include <cmath>

using namespace meltest;

TEST_SUITE("mel built-ins")
{
static double number(const std::string& source)
{
    return mel::eval(source).get<double>();
}

TEST_CASE("math")
{
    CHECK(run("abs(-3);") == "3");
    CHECK(run("abs(-3.5);") == "3.5");
    CHECK(run("abs -3;") == "3");
    CHECK(run("`sqrt 16`;") == "4.0");
    CHECK(run("pow(2, 10);") == "1024.0");
    CHECK(run("floor(-1.5);") == "-2.0");
    CHECK(run("ceil(1.2);") == "2.0");
    CHECK(run("trunc(-1.7);") == "-1.0");
    CHECK(run("fmod(7.5, 2);") == "1.5");
    CHECK(run("sign(-2);") == "-1");
    CHECK(run("min(1, 2);") == "1");
    CHECK(run("max(1, 2.5);") == "2.5");
    CHECK(run("clamp(0, 10, 15);") == "10");
    CHECK(run("clamp(0.0, 1.0, 0.25);") == "0.25");
    CHECK(number("sin(0);") == 0.0);
    CHECK(number("cos(3.14159265358979);") == doctest::Approx(-1));
    CHECK(number("sind(90);") == doctest::Approx(1));
    CHECK(number("atan2(1, 1);") == doctest::Approx(std::atan2(1, 1)));
    CHECK(number("deg_to_rad(180);") == doctest::Approx(3.14159265358979));
    CHECK(number("rad_to_deg(deg_to_rad(33));") == doctest::Approx(33));
    CHECK(run("mag(<<3,4,0>>);") == "5.0");
    CHECK(run("mag <<3,4,0>>;") == "5.0");
    CHECK(run("dot(<<1,2,3>>, <<4,5,6>>);") == "32.0");
    CHECK(run("cross(<<1,0,0>>, <<0,1,0>>);") == "{\"__tuple__\":[0.0,0.0,1.0]}");
    CHECK(run("unit(<<0,0,2>>);") == "{\"__tuple__\":[0.0,0.0,1.0]}");
    CHECK(run("unit(<<0,0,0>>);") == "{\"__tuple__\":[0.0,0.0,0.0]}");
    const json rotated = mel::eval("rot(<<1,0,0>>, <<0,0,1>>, deg_to_rad(90));")["__tuple__"];
    CHECK(rotated[0].get<double>() == doctest::Approx(0));
    CHECK(rotated[1].get<double>() == doctest::Approx(1));
    CHECK(number("angle(<<1,0,0>>, <<0,1,0>>);") == doctest::Approx(1.5707963268));
    CHECK(run("linstep(0, 10, 5);") == "0.5");
    CHECK(run("smoothstep(0, 1, 0.5);") == "0.5");
    CHECK(run("seed(5); $melR1 = rand(1); seed 5; $melR2 = `rand 1`; $melR1 == $melR2;") == "1");
    for (int i = 0; i < 50; ++i)
    {
        const double d = number("rand(2, 4);");
        CHECK((d >= 2 && d < 4));
    }
    CHECK(run("hsv_to_rgb(<<0, 1, 1>>);") == "{\"__tuple__\":[1.0,0.0,0.0]}");
    CHECK(run("rgb_to_hsv(<<0, 1, 0>>);").find("0.333333") != std::string::npos);
    CHECK(run("equivalent(0.1, 0.1000001);") == "1");
    CHECK_FALSE(failure("sqrt(-1);").empty());
    CHECK_FALSE(failure("log(0);").empty());
    CHECK(failure("sqrt();") == "Wrong number of arguments on call to sqrt.");
}

TEST_CASE("strings")
{
    CHECK(run("size(\"hello\");") == "5");
    CHECK(run("substring(\"hello\", 2, 4);") == "\"ell\"");
    CHECK(run("substring(\"hello\", 2, 40);") == "\"ello\"");
    CHECK(run("substring(\"hello\", 4, 2);") == "\"\"");
    CHECK(run("startString(\"hello\", 2);") == "\"he\"");
    CHECK(run("endString(\"hello\", 2);") == "\"lo\"");
    CHECK(run("startsWith(\"hello\", \"he\");") == "1");
    CHECK(run("endsWith(\"hello\", \"he\");") == "0");
    CHECK(run("strcmp(\"a\", \"b\");") == "-1");
    CHECK(run("strcmp(\"a\", \"a\");") == "0");
    CHECK(run("strip(\"  a b\\n\");") == "\"a b\"");
    CHECK(run("toupper \"aB1\";") == "\"AB1\"");
    CHECK(run("tolower(\"aB1\");") == "\"ab1\"");
    CHECK(run("capitalizeString \"abc\";") == "\"Abc\"");
    CHECK(run("encodeString(\"a\\\"b\\n\\\\\");") == "\"a\\\\\\\"b\\\\n\\\\\\\\\"");
    CHECK(run("substituteAllString(\"a.b.c\", \".\", \"_\");") == "\"a_b_c\"");
    CHECK(run("format -stringArg \"x\" -stringArg 5 \"^1s has ^2s, ^1s ^\";") == "\"x has 5, x ^\"");
    CHECK(run("format(\"-s\", \"x\", \"<^1s>\");") == "\"<x>\"");
    CHECK(run("shortNameOf(\"|a|b|c\");") == "\"c\"");
    CHECK(run("rootOf(\"|a|b|c\");") == "\"|a\"");
    CHECK(run("plugNode(\"a|b.tx\");") == "\"a|b\"");
    CHECK(run("plugAttr(\"b.c.d\");") == "\"c.d\"");
    CHECK(run("formValidObjectName(\"1 a-b\");") == "\"_1_a_b\"");
    CHECK(run("stringAddPrefix(\"p_\", {\"a\",\"b\"});") == "[\"p_a\",\"p_b\"]");
}

TEST_CASE("match and substitute")
{
    CHECK(run("match(\"[0-9]+$\", \"joint12\");") == "\"12\"");
    CHECK(run("match \"a*b\" \"xaaab\";") == "\"aaab\"");
    CHECK(run("match(\"[^|]*$\", \"|a|b|leaf\");") == "\"leaf\"");
    CHECK(run("match(\"^.*/\", \"/usr/lib/x\");") == "\"/usr/lib/\"");
    CHECK(run("match(\"z\", \"abc\");") == "\"\"");
    CHECK(run("match(\"a.c\", \"xabcx\");") == "\"abc\"");
    CHECK(run("match(\"\\\\.[a-z]+$\", \"file.mel\");") == "\".mel\"");
    CHECK(run("match(\"(ab)+\", \"xababy\");") == "\"abab\"");
    CHECK(run("match(\"(a[0-9])*z\", \"a1a2z\");") == "\"a1a2z\"");
    CHECK(run("match(\"-?[0-9]+\", \"x-12\");") == "\"-12\"");
    CHECK(run("match(\"a+\", \"caaandaaa\");") == "\"aaa\"");
    CHECK(run("match(\"[a-c_]+\", \"xx_ab-c\");") == "\"_ab\"");
    CHECK(run("match(\"()*\", \"abc\");") == "\"\"");
    CHECK(run("substitute(\"[0-9]+\", \"a12b34\", \"#\");") == "\"a#b34\"");
    CHECK(run("substitute \".*|\" \"|a|b|c\" \"\";") == "\"c\"");
    CHECK(run("substitute(\"x\", \"abc\", \"y\");") == "\"abc\"");
    CHECK(run("substitute(\"^\", \"abc\", \"p_\");") == "\"p_abc\"");
    CHECK(run("substitute(\"_L$\", \"arm_L\", \"_R\");") == "\"arm_R\"");
    CHECK(run("gmatch(\"fooBar\", \"foo*\");") == "1");
    CHECK(run("gmatch(\"fooBar\", \"f??B[a-c]r\");") == "1");
    CHECK(run("gmatch(\"fooBar\", \"foo\");") == "0");
    CHECK(run("gmatch \"a.b\" \"*.b\";") == "1");
    CHECK_FALSE(failure("match(\"(a\", \"a\");").empty());
}

TEST_CASE("tokenize and friends")
{
    CHECK(value("string $b[]; int $n = `tokenize \"a_b__c\" \"_\" $b`;", "$n", "int") == "3");
    CHECK(value("string $b[]; tokenize(\"a_b__c\", \"_\", $b);", "$b", "string[]") == "[\"a\",\"b\",\"c\"]");
    CHECK(value("string $b[]; tokenize \" a  b\" $b;", "$b", "string[]") == "[\"a\",\"b\"]");
    CHECK(value("string $b[]; tokenizeList(\"a \\\"b c\\\" d\", $b);", "$b", "string[]") == "[\"a\",\"b c\",\"d\"]");
    CHECK(run("stringToStringArray(\"a,b;c\", \",;\");") == "[\"a\",\"b\",\"c\"]");
    CHECK(run("stringArrayToString({\"a\",\"b\"}, \", \");") == "\"a, b\"");
    CHECK(failure("int $melTok[]; tokenize \"a b\" $melTok;") == "tokenize: argument 2 must be a string[] variable.");
}

TEST_CASE("arrays")
{
    const std::string abc = "{\"a\",\"b\",\"c\",\"b\"}";
    CHECK(run("stringArrayContains(\"b\", " + abc + ");") == "1");
    CHECK(run("stringArrayContains(\"z\", " + abc + ");") == "0");
    CHECK(run("stringArrayFind(\"b\", 0, " + abc + ");") == "1");
    CHECK(run("stringArrayFind(\"b\", 2, " + abc + ");") == "3");
    CHECK(run("stringArrayFind(\"z\", 0, " + abc + ");") == "-1");
    CHECK(run("stringArrayCount(\"b\", " + abc + ");") == "2");
    CHECK(run("stringArrayRemove({\"b\"}, " + abc + ");") == "[\"a\",\"c\"]");
    CHECK(run("stringArrayRemoveExact({\"b\"}, " + abc + ");") == "[\"a\",\"c\",\"b\"]");
    CHECK(run("stringArrayRemoveDuplicates(" + abc + ");") == "[\"a\",\"b\",\"c\"]");
    CHECK(run("stringArrayCatenate({\"a\"}, {\"b\"});") == "[\"a\",\"b\"]");
    CHECK(run("stringArrayAddPrefix({\"a\"}, \"x\");") == "[\"xa\"]");
    CHECK(run("stringArrayRemovePrefix({\"xa\",\"b\"}, \"x\");") == "[\"a\",\"b\"]");
    CHECK(value("string $l[] = " + abc + "; stringArrayRemoveAtIndex(1, $l);", "$l", "string[]") == "[\"a\",\"c\",\"b\"]");
    CHECK(value("string $l[] = {\"a\"}; stringArrayInsertAtIndex(0, $l, \"z\");", "$l", "string[]") == "[\"z\",\"a\"]");
    CHECK(value("string $l[] = {\"a\"}; appendStringArray($l, {\"b\",\"c\"}, 2);", "$l", "string[]") == "[\"a\",\"b\",\"c\"]");
    CHECK(value("string $l[] = {\"a\"}; AppendStringArray $l {\"b\",\"c\"} 1;", "$l", "string[]") == "[\"a\",\"b\"]");
    CHECK(value("string $l[] = {\"b\",\"a\"}; string $s[] = sort($l);", "$s[0] + $l[0]", "string") == "\"ab\"");
    CHECK(run("sort({3,1,2});") == "[1,2,3]");
    CHECK(run("`sort {2.5, 1.5}`;") == "[1.5,2.5]");
    CHECK(run("floatArrayContains(1.5, {1.5, 2.5});") == "1");
    CHECK(run("floatArrayFind(2.5, 0, {1.5, 2.5});") == "1");
    CHECK(run("floatArrayRemove({1.5}, {1.5, 2.5});") == "[2.5]");
    CHECK(run("floatArrayToString({1.5, 2.0}, \",\");") == "\"1.5,2\"");
    CHECK(run("intArrayContains(2, {1, 2});") == "1");
    CHECK(run("intArrayFind(2, 0, {1, 2});") == "1");
    CHECK(run("intArrayRemove({1}, {1, 2, 1});") == "[2]");
    CHECK(run("intArrayToString({1, 2}, \"-\");") == "\"1-2\"");
    CHECK(value("int $l[] = {1,2}; intArrayInsertAtIndex(1, $l, 9);", "$l", "int[]") == "[1,9,2]");
    CHECK(value("float $l[] = {1.0,2.0}; floatArrayRemoveAtIndex(0, $l);", "$l", "float[]") == "[2.0]");
}

TEST_CASE("paths")
{
    CHECK(run("dirname(\"/a/b/c.mel\");") == "\"/a/b\"");
    CHECK(run("dirname(\"c.mel\");") == "\".\"");
    CHECK(run("basename(\"/a/b/c.mel\", \".mel\");") == "\"c\"");
    CHECK(run("basename(\"/a/b/c.mel\", \"\");") == "\"c.mel\"");
    CHECK(run("basenameEx(\"/a/b/c.v1.mel\");") == "\"c.v1\"");
    CHECK(run("fileExtension(\"/a.b/c.mel\");") == "\"mel\"");
    CHECK(run("fileExtension(\"/a.b/c\");") == "\"\"");
    CHECK(run("fromNativePath(\"a/b\");") == "\"a/b\"");
    run("putenv \"MEL_TEST_VAR\" \"some value\";");
    CHECK(run("getenv \"MEL_TEST_VAR\";") == "\"some value\"");
    CHECK(run("getenv(\"MEL_TEST_NOT_SET\");") == "\"\"");
}

TEST_CASE("files")
{
    const Folder folder("files");
    folder.file("old.txt", "");
    std::filesystem::remove(folder.path / "moved.txt");
    const std::string path = folder.str() + "/data.txt";
    run("int $melId = `fopen \"" + path + "\" \"w\"`; fprint $melId \"one two\\n\"; fprint($melId, (\"three\" + 3)); fclose $melId;");
    CHECK(run("$melId = fopen(\"" + path + "\", \"r\"); fgetline($melId);") == "\"one two\\n\"");
    CHECK(run("feof($melId);") == "0");
    CHECK(run("fgetline $melId;") == "\"three3\"");
    CHECK(run("feof $melId;") == "1");
    run("frewind $melId;");
    CHECK(run("fgetword($melId);") == "\"one\"");
    CHECK(run("`fgetword $melId`;") == "\"two\"");
    run("frewind $melId; string $melText = \"\";");
    CHECK(run("$melText = `fread $melId $melText`;") == "\"one two\\nthree3\"");
    run("fclose($melId);");
    CHECK(failure("fgetline $melId;") == "fgetline: the file is not open.");
    CHECK(run("fopen(\"" + folder.str() + "/none/none.txt\", \"r\");") == "0");
    CHECK(run("filetest -f \"" + path + "\";") == "1");
    CHECK(run("filetest -d \"" + path + "\";") == "0");
    CHECK(run("`filetest -d \"" + folder.str() + "\"`;") == "1");
    CHECK(run("filetest -r \"" + path + ".no\";") == "0");
    CHECK(run("sysFile -makeDir \"" + folder.str() + "/sub/dir\";") == "1");
    CHECK(run("sysFile -copy \"" + folder.str() + "/sub/copy.txt\" \"" + path + "\";") == "1");
    CHECK(run("sysFile -rename \"" + folder.str() + "/moved.txt\" \"" + folder.str() + "/old.txt\";") == "1");
    CHECK(run("getFileList -folder (\"" + folder.str() + "\" + \"/\") -filespec \"*.txt\";") == "[\"data.txt\",\"moved.txt\"]");
    CHECK(run("sysFile -delete \"" + folder.str() + "/sub/copy.txt\";") == "1");
    CHECK(run("sysFile -removeEmptyDir \"" + folder.str() + "/sub/dir\";") == "1");
    CHECK(run("sysFile -delete \"" + folder.str() + "/nothing.txt\";") == "0");
}

TEST_CASE("time and version")
{
    CHECK(number("float $melStart = `timerX`; timerX -startTime $melStart;") >= 0.0);
    CHECK(run("date -format \"YYYY.CC\";").size() == 9);
    CHECK(run("size(`date -time`);") == "8");
    CHECK(run("getApplicationVersionAsFloat();") == "2024.0");
    CHECK(run("if (`getApplicationVersionAsFloat` >= 2022) print \"\"; 1;") == "1");
}
}
