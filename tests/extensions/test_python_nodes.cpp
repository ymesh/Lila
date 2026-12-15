#include "Isolate.h"

#include "io/SceneFile.h"
#include "python/Python.h"
#include "rigmath/MathNodes.h"
#include "scene/SceneCommands.h"

#include <doctest/doctest.h>

using namespace lila;

// Python can't start again after the python extension test shuts it down, so this runs as its own ctest.
TEST_CASE("python nodes API: instances and arrays" * doctest::skip())
{
    isolate();
    scene::registerCommands();
    io::registerCommands();
    REQUIRE(python::init({"lila_extensions_tests"}));
    python::Result r = python::run("from lila import nodes, ops\n"
                                   "ops.newScene()\n"
                                   "src = nodes.node(ops.polyCube(name='Bolt')[0])\n"
                                   "a = nodes.instance(src)\n"
                                   "b, c = nodes.instance(src, a)\n"
                                   "r = nodes.instance(src, reference=True, name='BoltRef')\n"
                                   "assert a.is_instance and b.is_instance and r.is_instance\n"
                                   "assert not src.is_instance and src.instance_kind == 'source'\n"
                                   "assert a.instance_kind == 'instance' and r.instance_kind == 'reference'\n"
                                   "assert c.instance_source == src, c.instance_source\n"
                                   "assert r.name == 'BoltRef'\n"
                                   "assert set(src.instances()) == {a, b, c, r}, src.instances()\n"
                                   "assert src not in src.instances()\n"
                                   "a.make_unique()\n"
                                   "assert not a.is_instance and a.instance_source is None and a.instances() == []\n"
                                   "loc = nodes.locator()\n"
                                   "assert not loc.is_instance and loc.instances() == []\n"
                                   "spoke = nodes.node(ops.polyCube(name='Spoke')[0])\n"
                                   "spoke.move(100, 0, 0)\n"
                                   "arr = nodes.array(spoke, mode='radial', count=6, center=(0, 0, 0), axis='y', name='Wheel')\n"
                                   "assert arr.is_array and not spoke.is_array and arr.name == 'Wheel'\n"
                                   "assert arr.array_sources() == [spoke]\n"
                                   "assert len(arr.array_copies()[spoke]) == 5, arr.array_copies()\n"
                                   "arr.count = 4\n"
                                   "assert arr.count == 4 and len(arr.array_copies()[spoke]) == 3\n"
                                   "row = nodes.array(nodes.node(ops.polyCube()[0]), count=3, offset=(50, 0, 0))\n"
                                   "assert len(row.array_copies()[row.array_sources()[0]]) == 2\n"
                                   "grp = arr.bake_array()\n"
                                   "assert not grp.is_array and grp.name == 'Wheel' and len(grp.children) == 4, grp.children\n"
                                   "assert all(c.is_instance for c in grp.children if c != spoke)\n");
    CHECK(r.ok);
    python::shutdown();
}

TEST_CASE("python expressions: typed ports, statements, errors and state" * doctest::skip())
{
    isolate();
    scene::registerCommands();
    io::registerCommands();
    rigmath::registerTypes();
    rigmath::registerCommands();
    REQUIRE(python::init({"lila_extensions_tests"}));
    python::Result r = python::run(
        "from lila import ops\n"
        "ops.newScene()\n"
        "ops.spaceLocator(name='ctrl')\n"
        "ops.spaceLocator(name='box')\n"
        "ops.setAttr('ctrl.tx', 3)\n"
        "code = ('out = Matrix.make_translation(Vector(src[3][0] * gain, 0, 0))\\n'\n"
        "        'at = Vector(1, 2, 3)\\n'\n"
        "        'label = \"hi\"\\n')\n"
        "ops.pythonExpression(name='aim', code=code, inputs={'src': 'ctrl.worldMatrix', 'gain': 'float'},\n"
        "                     outputs={'out': 'box.offsetParentMatrix', 'at': 'vector', 'label': 'string'})\n"
        "ops.setAttr('aim.gain', 2)\n"
        "assert ops.getAttr('aim.error') == '', ops.getAttr('aim.error')\n"
        "assert abs(ops.getAttr('box.worldMatrix')[12] - 6) < 1e-9, ops.getAttr('box.worldMatrix')\n"
        "assert list(ops.getAttr('aim.at')) == [1, 2, 3], ops.getAttr('aim.at')\n"
        "assert ops.getAttr('aim.label') == 'hi'\n"
        "ops.pythonExpression(name='one', code='sqrt(16) + 1')\n"
        "assert ops.getAttr('one.output') == 5\n"
        "ops.pythonExpression(name='bad', code='x = 1\\nraise ValueError(\"nope\")')\n"
        "e = ops.getAttr('bad.error')\n"
        "assert e == 'line 2: ValueError: nope', e\n"
        "ops.pythonExpression('bad', code='x = 1\\nif x\\n    y = 2')\n"
        "assert ops.getAttr('bad.error').startswith('line 2: SyntaxError: '), ops.getAttr('bad.error')\n"
        "ops.pythonExpression(name='typed', code='v = \"a\"', outputs={'v': 'float'})\n"
        "assert 'v needs a number' in ops.getAttr('typed.error'), ops.getAttr('typed.error')\n"
        "acc = ('if first:\\n'\n"
        "       '    state[\"n\"] = 0\\n'\n"
        "       'state[\"n\"] += 1\\n'\n"
        "       'total = state[\"n\"]\\n'\n"
        "       'f = frame\\n'\n"
        "       'perSecond = 1 / dt\\n')\n"
        "ops.pythonExpression(name='acc', code=acc, outputs={'total': 'float', 'f': 'float', 'perSecond': 'float'}, stateful=True, startFrame=1)\n"
        "ops.currentTime(0.5)\n"
        "fps = ops.getAttr('acc.perSecond')\n"
        "assert fps > 1 and abs(ops.getAttr('acc.f') - 0.5 * fps) < 1e-6, (fps, ops.getAttr('acc.f'))\n"
        "assert ops.getAttr('acc.total') == 0.5 * fps, ops.getAttr('acc.total')\n"
        "ops.currentTime(3 / fps)\n"
        "assert ops.getAttr('acc.total') == 3, ops.getAttr('acc.total')\n"
        "ops.setAttr('acc.code', 'state[\"f\"] = lambda: 0')\n"
        "ops.currentTime(4)\n"
        "assert 'pickle' in ops.getAttr('acc.error'), ops.getAttr('acc.error')\n"
        "for i in range(64):\n"
        "    ops.spaceLocator(name='p%d' % i)\n"
        "    ops.pythonExpression(name='x%d' % i, code='sum(range(20000)) * 0 + %d' % i, outputs={'output': 'p%d.tx' % i} if False else None)\n"
        "    ops.connectAttr('x%d.output' % i, 'p%d.tx' % i)\n"
        "assert [ops.getAttr('p%d.tx' % i) for i in range(64)] == list(range(64))\n"
        "ops.setAttr('x0.code', 'sum(range(20000)) * 0 + 100')\n"
        "assert ops.getAttr('p0.tx') == 100\n");
    CHECK(r.ok);
    python::shutdown();
}
