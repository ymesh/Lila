"""Runs a Maya tool's own pytest suite inside lilabatch and groups its failures by message.

lilabatch -q -b scripts/maya_tool_tests.py <tests folder> [pytest arguments...]

Tests written for mayapy run against Lila's Maya Compatibility this way. pytest comes from the corpus's _deps folder
(LILA_MAYA_DEPS, or X:/maya-corpus/_deps). The tool's pytest.ini addopts are replaced, so its own options don't get in the way.
"""

import collections
import os
import sys

# Tools' tests change preferences as they would Maya's (up axis, playback speed): never in someone's own Lila config.
if not os.environ.get("LILA_CONFIG_DIR"):
    sys.exit("maya_tool_tests.py: set LILA_CONFIG_DIR to a scratch folder first; the tools' tests change preferences")

deps = os.environ.get("LILA_MAYA_DEPS") or "X:/maya-corpus/_deps"
sys.path.insert(0, deps)

import pytest  # noqa: E402

folder, extra = sys.argv[1], sys.argv[2:]
os.chdir(folder)
messages = collections.Counter()
examples = collections.defaultdict(list)


class Failures:
    def pytest_runtest_logreport(self, report):
        if not report.failed:
            return
        crash = getattr(report.longrepr, "reprcrash", None)
        message = (crash.message if crash else str(report.longrepr)).strip().split("\n")[0][:170]
        messages[message] += 1
        examples[message].append(report.nodeid.split("::")[-1])


code = pytest.main(["-p", "no:cacheprovider", "-o", "addopts=", "-q", "--tb=no", *(extra or ["."])], plugins=[Failures()])
print("\nFailures by message:")
for message, count in messages.most_common():
    print(f"{count:4}  {message}  ({', '.join(examples[message][:3])})")
sys.exit(int(code))
