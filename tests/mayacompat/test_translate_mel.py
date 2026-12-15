"""MEL to Python: what it writes, and that a proc and its function give the same results, errors, printing and scene."""

import os
import re
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import translate_kit as kit  # noqa: E402
from maya import cmds, mel, utils  # noqa: E402
from maya._translate import mel as translator  # noqa: E402
from maya._translate.mel import python_of  # noqa: E402

BUSY = """
a = cmds.polyCube(name="a")[0]
g = cmds.group(empty=True, name="grp")
cmds.createNode("joint", name="jj", parent=g)
cmds.createNode("joint", name="kk", parent="jj")
cmds.setAttr("grp.r", 10, 20, 30)
cmds.setAttr("grp.t", 1, 2.5, 3)
cmds.addAttr("grp", longName="note", dataType="string")
cmds.select("a")
"""

# {what: (MEL, calls of go)}. Each call runs both ways, in an empty scene and in a busy one.
CONVERTS = {
    "whole numbers": ("proc int go(int $a, int $b) { int $c = $a + $b * 2 - 1; $c += 3; $c -= $a; $c *= 2; $c++; --$c; return -$c; }",
                      ["go(3, 4)", "go(-3, 0)"]),
    "division": ("proc string go(int $a, float $f) { return ($a / 4) + \" \" + ($a % 4) + \" \" + ($a / 4.0) + \" \" + ($f / 2) + \" \" + ($f % 3); }",
                 ["go(7, 1.5)", "go(-7, -8.25)", "go(0, 0)"]),
    "division that may fail": ("proc int go(int $a, int $b) { return $a / $b; }", ["go(7, 2)", "go(-7, 2)", "go(7, -2)", "go(7, 0)"]),
    "remainder that may fail": ("proc float go(float $a, float $b) { $a %= $b; return $a; }", ["go(7, 2)", "go(-7.5, 2)", "go(7, 0)"]),
    "a guarded divisor": ("proc int go(int $a, int $b) { if ($b != 0) return $a / $b; return -1; }", ["go(7, 2)", "go(7, 0)"]),
    "float to int": ("proc int go(float $f) { int $i = $f; int $j = floor($f); return $i * 1000 + $j + ceil($f) * 10 + (int)($f * 2); }",
                     ["go(2.7)", "go(-2.7)", "go(0)"]),
    "int to float": ("proc float go(int $i) { float $f = $i; $f /= 2; return $f; }", ["go(3)", "go(4)"]),
    "floats as text": ("proc string go(float $f) { float $w = 3; string $s = $f; return $s + \" \" + $w + \" \" + ($f * 2) + \" \" + 0.1 + \" \" + 1e10; }",
                       ["go(0.1)", "go(1.0)", "go(123456789.123)", "go(0.1234567891234)", "go(-1e-7)", "go(1e20)"]),
    "rounding": ("proc string go(float $f) { return floor($f) + \" \" + ceil($f) + \" \" + trunc($f) + \" \" + abs($f); }",
                 ["go(-0.5)", "go(0)", "go(2.5)", "go(-2.5)"]),
    "powers": ("proc float go(int $a, float $f) { return $a ^ 2 + pow($f, 3); }", ["go(3, 1.5)", "go(-3, -2)"]),
    "trigonometry": ("proc string go(float $f) { return sin($f) + \" \" + cosd($f) + \" \" + deg_to_rad($f) + \" \" + rad_to_deg($f) + \" \" + "
                     "atan2($f, 2) + \" \" + sqrt(abs($f)) "
                     "+ \" \" + fmod($f, 2) + \" \" + hypot($f, 1) + \" \" + asind(0.5); }", ["go(30)", "go(-0.7)"]),
    "limits": ("proc string go(int $i, float $f) { return min($i, 3) + \" \" + max($f, $i) + \" \" + clamp(0, 5, $i) + \" \" + clamp(0, 1, $f) + \" "
               "\" + max(1, 2.0); }",
               ["go(7, 0.25)", "go(-7, -3)"]),
    "text and numbers joined": ("proc string go(string $s, int $i) { return $i + 1 + $s + $i + 1 + ($i == 1) + \"{x}\\\"'\\\\\"; }",
                                ["go(\"a\", 1)", "go(\"\", 2)"]),
    "comparisons": ("proc int go(string $a, string $b) { int $n = ($a == $b); $n += ($a < $b) * 2; return $n + ($a != \"x\") * 4 + (!($a == $b)) * 8; }",
                    ["go(\"a\", \"b\")", "go(\"b\", \"b\")", "go(\"x\", \"B\")"]),
    "a number compared with text": ("proc int go(int $i) { return $i == \"3\"; }", ["go(3)", "go(4)"]),
    "truth": ("proc int go(int $i, float $f) { if ($i && !$f) return 1; if ($i || $f) return 2; return !$i; }",
              ["go(1, 0)", "go(0, 0.5)", "go(0, 0)", "go(2, 2)"]),
    "truth as a number": ("proc int go(int $i, float $f) { int $n = $i && $f; return $n * 10 + ($i || $f) + !(!$i) * 100; }",
                          ["go(5, 0)", "go(5, 2.5)", "go(0, 0)"]),
    "a ?:": ("proc string go(int $i) { string $s = $i > 2 ? \"big\" : $i; float $f = $i ? 1 : 0.5; return $s + $f; }", ["go(1)", "go(3)", "go(0)"]),
    "nothing given a value": ("proc string go() { int $i; float $f; string $s; string $a[]; vector $v; return $i + \" \" + $f + \" \" + $s + size($a) "
                              "+ ($v.x); }", ["go()"]),
    "falling off the end": ("proc int go(int $i) { if ($i) return 3; }", ["go(0)", "go(1)"]),
    "returning nothing": ("proc go(int $i) { if ($i) return; print \"x\\n\"; }", ["go(0)", "go(1)"]),
    "returning converted": ("proc string go(int $i) { return $i; }", ["go(4)"]),
    "returning an array of one": ("proc string[] go(string $s) { return $s; }", ["go(\"q\")"]),
    "arrays read past the end": ("proc string go(string $a[], int $i) { return $a[0] + $a[2] + $a[$i] + \".\"; }",
                                 ["go({\"x\", \"y\", \"z\"}, 1)", "go({\"x\"}, 1)", "go({\"x\"}, -1)"]),
    "arrays that grow": ("proc string[] go(int $i) { string $a[]; $a[2] = \"c\"; $a[size($a)] = \"d\"; $a[$i] = \"e\"; $a[0] += \"f\"; return $a; }",
                         ["go(1)", "go(7)", "go(-1)"]),
    "an array that grows by its own element": ("proc string[] go(string $a[]) { $a[2] = $a[0]; $a[4] = $a[3] + $a[2]; return $a; }", ["go({})", "go({\"x\"})"]),
    "arrays with a size": ("proc int[] go() { int $a[3]; $a[1] = 4; $a[3] = 5; return $a; }", ["go()"]),
    "arrays from nothing": ("proc string[] go() { $a[0] = \"x\"; $a[1] = \"y\"; return $a; }", ["go()"]),
    "arrays of mixed numbers": ("proc float[] go(int $i) { float $a[] = {1, 2.5, $i}; $a[3] = $i; return $a; }", ["go(3)"]),
    "an array converted": ("proc string[] go() { int $a[] = {1, 2}; float $f[] = $a; $f[0] = 0.5; string $s[] = $f; return $s; }", ["go()"]),
    "arrays are copied": ("proc string[] go() { string $a[] = {\"x\"}; string $b[] = $a; $b[0] = \"y\"; $b[1] = \"z\"; return stringArrayCatenate($a, $b); }",
                          ["go()"]),
    "arrays given by reference": (
        "proc add(string $a[], string $s) { $a[size($a)] = $s; }\nproc reset(string $a[]) { string $n[] = {\"n\"}; $a = $n; }\n"
        "proc string[] go() { string $a[] = {\"x\"}; add($a, \"y\"); string $b[] = $a; reset($a); add $a \"z\"; return stringArrayCatenate($a, $b); }",
        ["go()"]),
    "a parameter returned": ("proc string[] same(string $a[]) { return $a; }\nproc int go() { string $a[] = {\"x\"}; string $b[] = same($a); $b[1] = "
                             "\"y\"; return size($a) * 10 + size($b); }",
                             ["go()"]),
    "a counting loop": ("proc string go(string $a[]) { string $s; int $i; for ($i = 0; $i < size($a); $i++) { $s += $a[$i] + $i; } return $s; }",
                        ["go({\"x\", \"y\"})", "go({})"]),
    "a loop down": ("proc string go(string $a[]) { string $s = \"\"; for ($i = size($a) - 1; $i >= 0; $i--) $s += $a[$i]; return $s; }",
                    ["go({\"x\", \"y\"})", "go({})"]),
    "a loop by two": ("proc int go(int $n) { int $t = 0; for ($i = 1; $i <= $n; $i += 2) $t += $i; return $t; }", ["go(6)", "go(0)"]),
    "a loop up to the last": ("proc string go(string $a[]) { string $s = \"\"; for ($i = 0; $i <= size($a) - 1; $i++) $s = $a[$i] + $s; return $s; }",
                              ["go({\"x\", \"y\"})"]),
    "a counter read afterwards": ("proc int go(int $n) { int $i; for ($i = 0; $i < $n; $i++) if ($i == 3) break; return $i; }", ["go(2)", "go(9)"]),
    "a counter the body moves": ("proc string go() { string $s; for ($i = 0; $i < 9; $i++) { if ($i == 2) { $i = 5; continue; } $s += $i; } return $s; }",
                                 ["go()"]),
    "a bound that moves": ("proc string[] go() { string $a[] = {\"x\"}; for ($i = 0; $i < size($a) && $i < 4; $i++) $a[size($a)] = $i; return $a; }", ["go()"]),
    "two counters": ("proc string go() { string $s; int $i, $j; for ($i = 0, $j = 9; $i < $j; $i++, $j -= 2) { if ($i == 1) continue; $s += $i + "
                     "\"-\" + $j + \" \"; } return $s; }", ["go()"]),
    "float counter": ("proc string go() { string $s; for (float $f = 0; $f < 1; $f += 0.25) $s += $f + \" \"; return $s; }", ["go()"]),
    "filling an array by a counter": (
        "proc string[] go(string $a[]) { string $b[]; int $n = 0; for ($s in $a) { if ($s == \"x\") continue; $b[$n] = $s; $n++; } string $c[]; for "
        "($i = 0; $i < size($b); $i++) "
        "{ $c[$i] = $b[$i] + \"2\"; } return $c; }", ["go({\"x\", \"y\", \"z\"})", "go({})"]),
    "filling at $n++": ("proc int[] go(int $k) { int $a[]; int $n = 0; for ($i = 0; $i < $k; $i++) if ($i % 2) $a[$n++] = $i; return $a; }", ["go(6)"]),
    "a loop over a changing array": ("proc int go() { string $a[] = {\"x\", \"y\"}; int $n = 0; for ($s in $a) { $a[size($a)] = $s; $n++; } return $n "
                                     "* 10 + size($a); }", ["go()"]),
    "loops with one counter": ("proc string go() { string $s = \"\"; int $i; for ($i = 0; $i < 4; $i++) { $s += $i; for ($i = 1; $i <= 2; $i += 2) "
                               "$s += \".\"; } return $s; }", ["go()"]),
    "a loop variable kept": ("proc string go(string $a[]) { string $s = \"none\"; for ($s in $a) { } return $s; }", ["go({\"x\", \"y\"})", "go({})"]),
    "a loop variable of another type": ("proc string go() { int $a[] = {1, 2}; string $t; for (string $s in $a) $t += $s; return $t; }", ["go()"]),
    "while and do": ("proc int go(int $n) { int $t = 0; while ($n > 0) { $n--; if ($n == 2) continue; $t += $n; } do { $t++; if ($t > 50) break; } "
                     "while ($t < 5); return $t; }", ["go(5)", "go(0)"]),
    "nested loops with one counter each": ("proc string go() { string $s; int $i, $j; for ($i = 0; $i < 2; $i++) for ($j = 0; $j < 2; $j++) { if ($j) "
                                           "break; $s += $i + \"\" + $j; } return $s; }", ["go()"]),
    "a switch": ("proc string go(string $s) { string $r = \"-\"; switch ($s) { case \"a\": case \"b\": $r = \"ab\"; break; case \"c\": return \"c\"; "
                 "default: $r = \"other\"; } return $r; }",
                 ["go(\"a\")", "go(\"b\")", "go(\"c\")", "go(\"d\")"]),
    "a switch on a number": ("proc int go(int $n) { int $r = 0; switch ($n * 2) { case 2: $r = 1; break; case 4: $r = 2; } return $r; }",
                             ["go(1)", "go(2)", "go(3)"]),
    "a switch in a loop": ("proc string go() { string $s; for ($i = 0; $i < 4; $i++) { switch ($i) { case 1: continue; default: $s += $i; break; } $s "
                           "+= \".\"; } return $s; }", ["go()"]),
    "blocks with their own variables": ("proc string go() { string $s = \"a\"; if (1) { string $s = \"b\"; $s += \"c\"; print ($s + \"\\n\"); } { int "
                                        "$s = 3; print $s; } return $s; }", ["go()"]),
    "a block's variable starts again": ("proc string go() { string $r; for ($i = 0; $i < 3; $i++) { int $n; string $a[]; $n++; $a[size($a)] = \"q\"; "
                                        "$r += $n + size($a); } return $r; }", ["go()"]),
    "names Python has": ("proc string go(string $list, int $in) { string $print = $list; int $len = size($print); int $lambda = $len + $in; return "
                         "$print + $lambda; }", ["go(\"ab\", 2)"]),
    "a variable named like a proc": ("proc int two() { return 2; }\nproc int go() { int $two = two(); return $two + two(); }", ["go()"]),
    "chained assignment": ("proc string go() { string $a, $b; $a = $b = \"x\"; int $i = $j = 2; return $a + $b + $i + $j; }", ["go()"]),
    "assignment in a condition": ("proc int go() { string $s[]; if (size($s = `ls -type joint`) > 0) return size($s); return -1; }", ["go()"]),
    "catch": ("proc string go(string $n) { int $e = catch(`delete $n`); if (catch(`select $n`)) $n += \"!\"; else $n += \"?\"; if (!catch(`select "
              "-clear`)) $n += \".\"; "
              "catchQuiet(`rename \"none\" \"x\"`); return $n + $e; }", ["go(\"a\")", "go(\"none\")"]),
    "catch keeps what worked": ("proc string go() { string $s = \"before\"; catch($s = `nodeType \"none\"`); catch($s = `nodeType \"persp\"`); return $s; }",
                                ["go()"]),
    "catch of what MEL itself raises": ("proc int go(int $a, int $b) { string $l[] = {\"x\"}; string $s; int $n = catch($a / $b); if (catch($s = "
                                        "$l[$b])) $n += 2; return $n; }",
                                        ["go(1, 0)", "go(1, -1)", "go(1, 5)"]),
    "errors": ("proc go(int $i) { if ($i) error (\"bad \" + $i); warning \"careful\"; warning (\"careful \" + $i); }", ["go(0)", "go(1)"]),
    "printing": ("proc go(string $s, float $f) { print $s; print \"\\n\"; print ($s + \"\\n\"); print $f; print (\"a\\nb\" + 3 + \"\\n\"); string "
                 "$a[] = {\"x\", \"y\"}; print $a; "
                 "float $g[] = {0.1, 2}; print $g; print(\"\\n\\n\"); print(\"\"); }", ["go(\"q\", 1)"]),
    "counting and cutting text": (
        "proc string go(string $s, int $n) { string $r = substring($s, 1, size($s) - 1) + \"|\" + substring($s, 2, 3) + \"|\" + substring($s, 2, "
        "size($s)) + \"|\" + startString($s, 2) + \"|\" "
        "+ endString($s, 2); if ($n > 0) $r += \"|\" + substring($s, $n, $n) + \"|\" + substring($s, $n + 1, $n + 2); return $r; }",
        ["go(\"abcdef\", 2)", "go(\"a\", 1)", "go(\"\", 3)", "go(\"abc\", 9)"]),
    "text changed": ("proc string go(string $s) { return toupper($s) + tolower($s) + strip(\" \\t\" + $s + \"\\n\") + substituteAllString($s, \"aa\", "
                     "\"b\") + capitalizeString($s) "
                     "+ startsWith($s, \"a\") + endsWith($s, \"a\"); }", ["go(\"aaab a\")", "go(\"\")", "go(\"Xa\")"]),
    "patterns": ("proc string go(string $s) { return match(\"[0-9]+$\", $s) + \"|\" + match(\"^[^_]*\", $s) + \"|\" + match(\"_.*_\", $s) + \"|\" + "
                 "substitute(\"[a-z]+\", $s, \"#\") + \"|\" "
                 "+ substitute(\"_\", $s, \"\") + \"|\" + match(\"x?b*\", $s) + \"|\" + match(\".\", $s); }",
                 ["go(\"ab_cd_12\")", "go(\"\")", "go(\"12\\n\")", "go(\"_B_\")"]),
    "splitting text": ("proc string go(string $s) { string $a[], $b[]; int $n = `tokenize $s \"_.\" $a`; tokenize $s $b; int $m = tokenize($s, "
                       "\"]-^\", $b); return $n + \" \" + $m "
                       "+ stringArrayToString($a, \",\") + size($b) + stringArrayToString(stringToStringArray($s, \"_\"), \"/\"); }",
                       ["go(\"a_b.c__d e]f^g-h\")", "go(\"\")", "go(\"___\")"]),
    "lists": (
        "proc string go() { string $a[] = {\"b\", \"a\", \"b\", \"c\"}; string $x[] = {\"c\"}; string $r = stringArrayContains(\"a\", $a) + "
        "stringArrayCount(\"b\", $a) "
        "+ stringArrayToString(sort($a), \"\") + stringArrayToString(stringArrayRemove($x, $a), \"\") + "
        "stringArrayToString(stringArrayRemoveDuplicates($a), \"\"); "
        "stringArrayRemoveAtIndex(0, $a); stringArrayRemoveAtIndex(9, $a); stringArrayInsertAtIndex(0, $a, \"z\"); appendStringArray($a, $x, 1); "
        "appendStringArray($a, $x, size($x)); "
        "$r += stringArrayToString($a, \"\") + stringArrayFind(\"c\", 0, $a) + stringArrayFind(\"q\", 0, $a); clear($a); $a[0] = \"w\"; return $r + size($a) "
        "+ stringArrayToString(stringArrayAddPrefix($x, \"p_\"), \"\"); }", ["go()"]),
    "vectors": ("proc string go(float $f) { vector $a = <<1, $f, 3>>, $b = <<0, 1, 0>>; vector $c = ($a + $b) * 2 - $b / $f; $c.x = 4; $c.y += 1; "
                "vector $n = unit(cross($a, $b)); float $l = $c; "
                "float $d = $a * $b; string $s = $c + \" \" + ($n.z) + \" \" + $l + \" \" + $d + mag($a) + ($a == $b); $a = -$a; return $s + $a; }",
                ["go(2)", "go(0.1)", "go(0)"]),
    "built-ins only MEL has": ("proc string go(string $s, int $i) { string $d = dirname($s); return $d + basename($s, \".ma\") + "
                               "interToUI(\"transX\") + gmatch($s, \"*.ma\") + `fileExtension $s` "
                               "+ isValidObjectName($s) + strcmp($s, \"b\") + sign($i); }", ["go(\"c:/x y/\\\"q\\\".ma\", -3)", "go(\"\", 0)"]),
    "exists": ("proc string go() { return `exists go` + exists(\"ls\") + `exists \"noSuchThing\"`; }", ["go()"]),
    "eval": ("proc go(string $n) { eval(\"group -em -n \" + $n); eval \"select -clear\"; eval (\"error \\\"\" + $n + \"\\\"\"); }", ["go(\"q\")"]),
    "a global": ("proc go(int $i) { global int $gTranslated; global string $gWords[]; global string $gWord; $gTranslated = $gTranslated + $i; "
                 "$gTranslated++; $gWords[$i] = \"a\\\"b\" + $i; "
                 "$gWord = $gWords[1] + size($gWords); for ($w in $gWords) print ($w + \"\\n\"); print ($gWord + $gTranslated + \"\\n\"); $gWord = \"\"; }",
                 ["go(1)", "go(2)"]),
    "commands": (
        "proc string[] go(string $n) { string $t = `createNode transform -n $n`; setAttr ($t + \".tx\") 4; setAttr ($t + \".t\") 1 2 3; setAttr -lock "
        "on ($t + \".ry\"); xform -ws -t 4 5 6 $t; "
        "select -r $t; string $s[] = `ls -sl -long`; string $k[] = `listRelatives -children $t`; parent $t `group -em`; string $j = `joint -p 1 2 3`; "
        "return stringArrayCatenate($s, {$j, size($k)}); }",
        ["go(\"q\")", "go(\"a\")"]),
    "what commands return": (
        "proc string go() { string $r; string $k[] = `listRelatives -c grp`; $r += size($k) + $k[0]; float $x = `getAttr grp.ty`; int $o = `getAttr "
        "\"grp.rotateOrder\"`; float $t[] = `getAttr grp.t`; "
        "$r += $x + $o + $t[1] + size($t); if (`objExists grp`) $r += \"!\"; if (`getAttr grp.visibility` == 1) $r += \"v\"; int $n = `objExists "
        "none`; $r += $n + `objExists a` + `nodeType jj`; "
        "float $p[3] = `xform -q -ws -t grp`; vector $v = `xform -q -ro grp`; $r += $p[2] + ($v.y); return $r + `objectType -isType joint jj` + "
        "`attributeQuery -exists -node grp tx`; }", ["go()"]),
    "lists as objects": ("proc go() { string $n[] = `ls -type joint`; string $e[]; select $n; print(size(`ls -sl`)); select -d $e; print(size(`ls "
                         "-sl`)); string $m[] = {\"grp\"}; delete $m; "
                         "catch(`delete $e`); }", ["go()"]),
    "repeated flags": ("proc string go() { string $c = `curve -d 1 -p 0 0 0 -p 1 1 1 -p 2 0 1 -k 0 -k 1 -k 2`; string $l[] = `ls -type joint -type "
                       "mesh`; return $c + size($l); }", ["go()"]),
    "keys": ("proc go(int $t) { string $o = `group -em`; setKeyframe -t $t -v 5 ($o + \".tx\"); setKeyframe -at ty -t 3 -v 1.5 $o; cutKey -t \"1:3\" "
             "-at ty $o; float $n = `currentTime -q`; "
             "currentTime ($n + 1); playbackOptions -min 2 -max 30; print(`playbackOptions -q -min`); }", ["go(4)"]),
    "flags that are numbers": ("proc go(string $n) { int $on = `objExists $n`; int $off = !$on; string $g = `group -em`; setAttr -keyable $on ($g + "
                               "\".tx\"); setAttr -lock ($on == 0) ($g + \".ty\"); "
                               "setAttr -lock $off ($g + \".tz\"); }", ["go(\"a\")", "go(\"none\")"]),
    "moving": ("proc go() { string $s[] = `spaceLocator`; move -r 1 2 3 $s[0]; move 1 0 0 $s[0]; rotate -r -os 0 45 0 $s[0]; scale 2 2 2 $s[0]; "
               "vector $v = <<3, 4, 5>>; move -a ($v.x) 0 1 $s[0]; "
               "xform -t 1 2 ($v.z) $s[0]; }", ["go()"]),
    "recursion": ("proc int go(int $n) { if ($n < 2) return 1; int $a = go($n - 1); int $b = go($n - 2); return $a + $b; }", ["go(8)"]),
    "deferred": ("proc later(string $n) { group -em -n $n; }\n"
                 "proc go() { evalDeferred \"later(\\\"d1\\\")\"; evalDeferred -lp \"later d2; select -clear\"; }", ["go()"]),
}

# {what: (the body of go, part of the reason)}
STAYS = {
    "text as a condition": ('string $s = "x"; if ($s) print $s;', "condition"),
    "text as a number": ('string $s = `ls -sl`[0]; int $i = $s;', "read as a number"),
    "an unknown command": ("notInLila -x 3;", "notInLila isn't in the file"),
    "an unknown flag": ("ls -notAFlag;", "flag -notAFlag"),
    "an attribute of any type": ('float $f = `getAttr "grp.something"`;', "isn't known (getAttr)"),
    "growth past 32 bits": ("int $h = 7; for ($i = 0; $i < 40; $i++) $h = $h * 31 + $i; print $h;", "32 bits"),
    "growth by adding": ("int $h = 1; int $k; for ($i = 0; $i < 40; $i++) { $k = $h; $h += $k; } print $h;", "32 bits"),
    "a product of unknowns": ("int $n = size(`ls`); print($n * $n * $n);", "32 bits"),
    "a case that runs on": ("int $i = 1; switch ($i) { case 1: print 1; case 2: print 2; break; }", "runs on"),
    "a variable of a closed block": ("if (1) { $x = 3; } print $x;", "outside the block"),
    "a hard pattern": ('print(match("(a|b)+", "ab"));', "may match differently"),
    "a switch flag given any number": ("int $n = size(`ls`); string $g = `group -em`; setAttr -lock $n ($g + \".tx\");", "0 or 1"),
    "MEL text naming a proc": ('eval("other()");', "names other"),
    "a first value for a global": ("global int $gFirst = 3;", "first value"),
    "a flag the interpreter misreads": ("xform -m 1 0 0 0 0 1 0 0 0 0 1 0 4 5 6 1 persp;", "xform -matrix"),
    "a matrix": ("matrix $m[2][2];", "matrices"),
    "text that may be a flag": ('string $f = "-sl"; ls $f;', "spell one of its flags"),
    "a command's unknown answer": ('string $s = `optionVar -q "x"`;', "isn't known (optionVar)"),
}

GOLDEN = """// Makes things.
// Twice.
global proc string[] makeAll(string $names[], int $count) // all of them
{
    string $made[];
    int $i;

    // one for each name
    for ($i = 0; $i < size($names); $i++)
    {
        $made[$i] = `group -em -n ($names[$i] + "_" + $count)`; // a group
        setAttr ($made[$i] + ".tx") $i;
        // end of the loop
    }
    if (size($made) == 0)
        error "Nothing to do";
    else if ($count > 3) {
        /* many
         * of them */
        select -r $made;
    } else
        select $made[0];
    return $made;
}

/* stays, because of
   its matrix */
proc int bad() {
    matrix $m[1][1]; // not this
    return 0;
}

proc callsBad() { bad(); }

// the window
proc ui(int $n)
{
    string $w = `window -title "Make" -widthHeight 200 100`;
    columnLayout -adjustableColumn true;
    string $f = `textField -text "a"`;
    button -label "Go" -command ("makeAll({\\"q\\"}, " + $n + ")");
    button -label "Clear" -command ("textField -e -text \\"\\" " + "\\"" + $f + "\\"; select -clear");
    button -label "Cancel" -command ("deleteUI " + "\\"" + $w + "\\"");
    showWindow $w;
}

string $start[] = {"x", "y"};
makeAll($start, 2); // go
// done
"""

GOLDEN_PYTHON = '''from maya import cmds


# Makes things.
# Twice.
def makeAll(names, count):  # all of them
    made = []

    # one for each name
    for i in range(len(names)):
        made.append(cmds.group(empty=True, name=f"{names[i]}_{count}"))  # a group
        cmds.setAttr(f"{made[i]}.tx", i)
        # end of the loop
    if len(made) == 0:
        cmds.error("Nothing to do")
    elif count > 3:
        # many
        # of them
        cmds.select(made, replace=True)
    else:
        cmds.select(made[0])
    return made


# the window
def ui(n):
    w = cmds.window(title="Make", widthHeight=(200, 100))
    cmds.columnLayout(adjustableColumn=True)
    f = cmds.textField(text="a")
    cmds.button(label="Go", command=lambda *_, n=n: makeAll(["q"], n))

    def callback_1(*_, f=f):
        cmds.textField(f, edit=True, text="")
        cmds.select(clear=True)

    cmds.button(label="Clear", command=callback_1)
    cmds.button(label="Cancel", command=lambda *_, w=w: cmds.deleteUI(w))
    cmds.showWindow(w)


start = ["x", "y"]
makeAll(start, 2)  # go
# done
'''


def captured(run):
    """What run() writes, as [printed text, warnings and errors], and what it gives."""
    files, kept = [tempfile.TemporaryFile() for _ in range(2)], []
    sys.stdout.flush()
    for fd, f in zip((1, 2), files):
        kept.append(os.dup(fd))
        os.dup2(f.fileno(), fd)
    try:
        result = run()
    finally:
        sys.stdout.flush()
        for fd, old in zip((1, 2), kept):
            os.dup2(old, fd)
            os.close(old)
    out = []
    for f in files:
        f.seek(0)
        out.append(f.read().decode().replace("\r", ""))
    # MEL and Python dress a message differently, and lilabatch leaves out the line breaks MEL prints.
    messages = [re.sub(r"^(\[\w+\]) # (?:Warning|Error): (.*) #$", r"\1 \2", x) for x in out[1].split("\n") if x and "Lila's Channel Box shows" not in x]
    return [out[0].replace("\n", ""), messages], result


def left_behind(setup, define, call):
    """Everything one way of running a proc leaves: its result or error, what it wrote and the scene."""
    cmds.file(new=True, force=True)
    exec(kit.HEAD + setup, {})
    mel.eval('global int $gTranslated; $gTranslated = 0; global string $gWords[]; clear($gWords); global string $gWord; $gWord = "";')
    cmds.currentTime(1)
    cmds.playbackOptions(min=1, max=24)
    ready = define()

    def run():
        try:
            result = call(ready)
        except Exception as e:
            return "error", "RuntimeError" if isinstance(e, RuntimeError) else type(e).__name__
        for _ in range(3):
            utils.processIdleEvents()
        return result

    wrote, result = captured(run)
    shared = [mel.eval(f"global {t}; {t.split()[1].rstrip('[]')}") for t in ("int $gTranslated", "string $gWords[]", "string $gWord")]
    return {"result": result, "type": kit._types(result), "printed": wrote[0], "messages": wrote[1], "globals": shared, "scene": kit.scene()}


class Behaviour(unittest.TestCase):
    def check(self, source, calls):
        text, report = python_of(source)
        self.assertEqual(report["left"], [], text)
        self.assertIsNone(report["error"])
        code = compile(text, "translated", "exec")

        def functions():
            space = {}
            exec(code, space)
            return space

        for setup in ("", BUSY):
            for call in calls:
                with self.subTest(call=call, busy=bool(setup)):
                    # The first run settles what a session keeps, such as the warning the first print shows.
                    a = left_behind(setup, lambda: mel.eval(source.replace("proc ", "global proc ")), lambda _: mel.eval(call))
                    b = left_behind(setup, functions, lambda space: eval(call.replace("{", "[").replace("}", "]"), space))
                    self.assertEqual(kit.differences(a, b), [], text)

    def test_converts(self):
        for name, (source, calls) in CONVERTS.items():
            with self.subTest(name=name):
                self.check(source, calls)

    def test_stays(self):
        for name, (body, why) in STAYS.items():
            with self.subTest(name=name):
                source = "proc other() {}\nproc go() {\n" + body + "\n}\nproc caller() { go(); }\n"
                text, report = python_of(source)
                self.assertEqual(report["procs"], ["other"], text)
                self.assertEqual([x[:2] for x in report["left"]], [(3, "go"), (5, "caller")])
                self.assertIn(why, report["left"][0][2])
                self.assertIn("calls go, which stays in MEL", report["left"][1][2])


class Returns(unittest.TestCase):
    """What the translator takes each command to return is what it returns."""

    OBJECTS = {
        "createNode": ["transform"], "shadingNode": ["multiplyDivide"], "rename": ["a", "b"], "skinCluster": ["jj", "a"], "isConnected": ["a.tx", "grp.tx"],
        "pointPosition": ["a.vtx[0]"],
        "arclen": ["cv"], "setAttr": ["grp.tx", 1], "connectAttr": ["grp.tx", "a.tx"], "addAttr": ["grp"], "deleteAttr": ["grp.note"],
        "pluginInfo": ["fbxmaya"], "attributeQuery": ["tx"],
        "getAttr": ["a.tx"], "connectionInfo": ["a.tx"], "disconnectAttr": ["a.ty", "free.ty"], **dict.fromkeys(translator.CONSTRAINTS, ["grp", "a"]),
        **dict.fromkeys("group nodeType duplicate cluster objExists exactWorldBoundingBox select delete listRelatives listConnections listHistory "
                        "listAttr xform polyEvaluate objectType".split(), ["a"]),
    }
    FLAGS = {"shadingNode": {"asUtility": True}, "curve": {"degree": 1, "point": [(0, 0, 0), (1, 1, 1)]},
             "addAttr": {"longName": "foo", "attributeType": "double"},
             "ikHandle": {"startJoint": "jj", "endEffector": "end"}}
    VALUES = {"isType": "joint", "isAType": "joint", "exists": "x"}

    def check(self, what, kind, name, *objects, **flags):
        with self.subTest(what=what):
            cmds.file(new=True, force=True)
            exec(kit.HEAD + BUSY, {})
            cmds.curve(degree=1, point=[(0, 0, 0), (1, 1, 1)], name="cv")
            cmds.setAttr("kk.tx", 2)
            cmds.setAttr("kk.rz", 10)
            cmds.setAttr(cmds.createNode("joint", name="end", parent="kk") + ".tx", 2)
            cmds.connectAttr("a.ty", cmds.createNode("transform", name="free") + ".ty")
            self.check_value(getattr(cmds, name)(*objects, **flags), *kind[:2])

    def check_value(self, value, kind, py):
        if py == "maybe" and value is None:
            return
        if py == "triple":
            self.assertEqual(len(value), 1)
            value, py = list(value[0]), "three"
        if py == "three":
            self.assertEqual(len(value), 3)
        if kind.endswith("[]"):
            self.assertIs(type(value), list)
            self.assertLessEqual({type(x) for x in value}, {{"string[]": str, "float[]": float}[kind]})
        elif kind == "number":
            self.assertIn(type(value), (int, float, bool))
        else:
            self.assertIs(type(value), bool if py == "bool" else {"none": type(None), "int": int, "float": float, "string": str}[kind])

    def test_commands(self):
        for name, kind in translator.CREATES.items():
            self.check(name, kind, name, *self.OBJECTS.get(name, []), **self.FLAGS.get(name, {}))
        for name, flags in translator.QUERIES.items():
            for flag, kind in flags.items():
                self.check(f"{name} -q {flag}", kind, name, *self.OBJECTS.get(name, []), query=True, **({flag: True} if flag else {}))
        for name, flags in translator.ASKED.items():
            for flag, kind in flags.items():
                given = {flag: self.VALUES.get(flag, True) if name != "attributeQuery" else True} if flag else {}
                self.check(f"{name} {flag}", kind, name, *self.OBJECTS.get(name, []), **given, **({"node": "a"} if name == "attributeQuery" else {}))
        for attr, kind in (("tx", translator.NUMBER), ("visibility", translator.NUMBER), ("translate", translator.TRIPLE), ("matrix", translator.FLOATS)):
            self.check(f"getAttr .{attr}", kind, "getAttr", f"grp.{attr}")

    def test_controls(self):
        try:
            from maya._ui import core
        except ImportError:
            self.skipTest("no Qt in this build")
        body = translator.Body(translator.File(""))
        for name in sorted(set(core.classes) - {"control", "layout", "dockControl", "window", "workspaceControl"}):
            cmds.window()
            cmds.columnLayout()
            if name == "menuItem":
                cmds.popupMenu()
            table = translator.flags_of(name)
            made = getattr(cmds, name)()
            self.check_value(made, *body.returns(name, "create", [], table, [])[:2])
            for flag in {f.name: f for f in table.values()}.values():
                kind, py, _ = body.returns(name, "query", [flag.name], table, [])
                if kind == "any" or flag.query_value or flag.name == "exists":
                    continue
                with self.subTest(control=name, flag=flag.name):
                    try:
                        value = getattr(cmds, name)(made, query=True, **{flag.name: True})
                    except RuntimeError:
                        continue
                    self.check_value(value, kind, py)


class Text(unittest.TestCase):
    maxDiff = None

    def test_golden(self):
        text, report = python_of(GOLDEN)
        self.assertEqual(text, GOLDEN_PYTHON)
        self.assertEqual(report["procs"], ["makeAll", "ui"])
        self.assertEqual([x[:2] for x in report["left"]], [(29, "bad"), (33, "callsBad")])

    def test_readable(self):
        """Common pieces come out as someone would write them."""
        for piece, line in {
            'string $s[] = `ls -sl`; if (size($s) > 0) print($s[0] + "\\n");': 'print(s[0])',
            'string $s[] = `ls -sl`; if (size($s) < 2) return; print($s[1]);': 'print(s[1], end="")',
            'string $s[] = `ls -sl`; for ($x in $s) select $x;': "for x in s:",
            'string $p[] = `listRelatives -p "a"`;': 'p = cmds.listRelatives("a", parent=True) or []',
            'if (!`objExists "a"`) select -cl;': 'if not cmds.objExists("a"):',
            'if (`window -exists "w"`) deleteUI "w";': 'if cmds.window("w", exists=True):',
            'float $f = `getAttr "a.tx"`;': 'f = float(cmds.getAttr("a.tx"))',
            'for ($i = 0; $i < 10; $i++) print $i;': "for i in range(10):",
        }.items():
            with self.subTest(piece=piece):
                text, report = python_of("proc go() { " + piece + " }")
                self.assertEqual(report["left"], [])
                self.assertIn(line, [x.strip() for x in text.split("\n")], text)

    def test_script(self):
        """The statements outside procs go together or not at all."""
        text, report = python_of('proc a() {}\nstring $s = "x";\na();\nprint($s + "\\n");\n')
        self.assertEqual(text, 'def a():\n    pass\n\n\ns = "x"\na()\nprint(s)\n')
        self.assertEqual(report["left"], [])
        text, report = python_of('proc a() {}\nprint "x";\nnotInLila;\n')
        self.assertEqual(text, "def a():\n    pass\n")
        self.assertEqual([x[:2] for x in report["left"]], [(3, "")])
        _, report = python_of("a();\nproc a() {}\n")
        self.assertIn("before it is defined", report["left"][0][2])

    def test_script_runs_alike(self):
        source = 'proc int two() { return 2; }\nstring $mtNames[] = {"q", "r"};\nfor ($mtName in $mtNames) group -em -n $mtName;\nglobal int $gTranslated = 5;\n$gTranslated += two();\n'
        text, report = python_of(source)
        self.assertEqual(report["left"], [])
        a = left_behind("", lambda: None, lambda _: mel.eval(source) and None)
        b = left_behind("", lambda: None, lambda _: exec(text, {}))
        self.assertEqual(kit.differences(a, b), [], text)

    def test_unreadable(self):
        text, report = python_of("proc go( {", "bad.mel")
        self.assertEqual((text, report["procs"], report["left"]), ("", [], []))
        self.assertIn("bad.mel", report["error"])

    def test_empty(self):
        self.assertEqual(python_of("")[0], "")

    def test_translates_on(self):
        """The output is what maya.translate reads."""
        from maya import translate

        text, report = translate.source(python_of(GOLDEN)[0])
        self.assertIsNone(report["error"])
        compile(text, "translated", "exec")


class Controls(unittest.TestCase):
    """Callbacks, pressed both ways."""

    SOURCE = """
proc made(string $n, int $i) { group -em -n ($n + $i); }
proc string go(int $i) {
    if (`window -exists trWindow`) deleteUI trWindow;
    window trWindow;
    columnLayout trCol;
    string $f = `textField -text "abc" trField`;
    intField -value 4 trInt;
    checkBox -label "on" -value ($i == 3) -changeCommand "made(\\"changed\\", 1)" trCheck;
    button -label "a" -command ("made(\\"pressed\\", " + $i + ")") trA;
    button -label "b" -command ("made(\\"" + $f + "\\", 2); select -clear;") trB;
    button -label "c" -command "made pressed 7" trC;
    button -label "d" -command "print \\"x\\\\n\\"" trD;
    button -label "e" -command "" trE;
    string $t = `textField -q -text $f`;
    int $n = `intField -q -value trInt`;
    int $c = `checkBox -q -value trCheck`;
    string $kids[] = `columnLayout -q -childArray trCol`;
    int $w = `window -q -exists trWindow`;
    return $t + $n + $c + $w + $kids[0] + `columnLayout -q -numberOfChildren trCol`;
}
"""

    def test_callbacks(self):
        try:
            from maya._ui import core
        except ImportError:
            self.skipTest("no Qt in this build")
        source = self.SOURCE
        text, report = python_of(source)
        self.assertEqual(report["left"], [], text)

        def pressed(result):
            for name in ("trA", "trB", "trC", "trD", "trE"):
                core.fire(item(name).script("command"), False)
            core.fire(item("trCheck").script("changeCommand"), True)
            return result

        def item(name):
            return next(i for i in core._matches(name, None))

        def functions():
            space = {}
            exec(text, space)
            return space

        for i in (3, 4):
            a = left_behind("", lambda: mel.eval(source.replace("proc ", "global proc ")), lambda _: pressed(mel.eval(f"go({i})")))
            b = left_behind("", functions, lambda space: pressed(space["go"](i)))
            self.assertEqual(core.errors, [])
            self.assertEqual(kit.differences(a, b), [], text)
            self.assertIn("|changed1", a["scene"]["maya"])


result = unittest.TextTestRunner(stream=sys.stdout).run(unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__]))
if not result.wasSuccessful():
    raise SystemExit(1)
