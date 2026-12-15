"""Apprentice lessons from Python.

Record a take, cut it into a lesson, edit and save it. Then follow it as a learner, or verify it.

    import lila.lessons as lessons
    lessons.record()                 # start recording
    ...                              # work, calling lessons.marker("Extrude the top") after each step
    take = lessons.stop()            # the recording folder
    draft = lessons.from_recording(take, title="Teddy bear", id="teddy-bear")
    lessons.edit("s1", text="Press {action:mesh.extrude} to extrude.")
    lessons.accept_checks()          # take every suggested check
    lessons.save(builtin=True)       # resources/lessons/teddy-bear in the source tree
    print(lessons.verify("teddy-bear"))

Every function runs a command (lessonRecord, lessonFromRecording, lessonEdit, lessonSave, lessonRun, lessonVerify, ...),
so MCP clients can do the same with run_command.
"""

from . import ops

__all__ = ["list", "info", "record", "marker", "stop", "status", "from_recording", "draft", "open", "edit", "accept_checks", "accept_targets",
           "save", "rerecord", "run", "step", "next", "back", "close_enough", "do_it", "chapter", "pause", "resume", "end",
           "verify", "replay", "notes", "note", "progress", "reset"]

_list = list


def list(rescan=False):
    """Every lesson found: id, title, source, chapters, steps, minutes and your progress."""
    return ops.lessons(rescan=rescan)


def info(lesson_id):
    """One lesson in full, with its health check and your progress."""
    return ops.lessonInfo(lesson_id)


def record(folder=None, interval=180.0):
    """Starts recording a lesson take, into folder or a new one under recordings."""
    if folder is None:
        return ops.lessonRecord(start=True, interval=interval)
    return ops.lessonRecord(start=True, dir=folder, interval=interval)


def marker(note=""):
    """Ends a step: the take so far becomes a step, titled by note."""
    return ops.lessonRecord(marker=note)


def stop():
    """Stops recording and returns the take's folder."""
    return ops.lessonRecord(stop=True)["dir"]


def status():
    """The recorder: recording, folder, elapsed seconds, markers and commands."""
    return ops.lessonRecord()


def from_recording(folder=None, title=None, id=None, include_agent=False, auto_chapter=True):
    """Cuts a take (the last one by default) into the lesson draft and returns it."""
    flags = {"includeAgent": include_agent, "autoChapter": auto_chapter}
    if title is not None:
        flags["title"] = title
    if id is not None:
        flags["id"] = id
    if folder is None:
        return ops.lessonFromRecording(**flags)
    return ops.lessonFromRecording(folder, **flags)


def draft():
    """The lesson draft being edited, or None."""
    return ops.lessonDraft()


def open(lesson):
    """Opens a saved lesson (id or package folder) as the draft."""
    return ops.lessonDraft(open=lesson)


def edit(step=None, **flags):
    """Edits the draft. Without step the flags change the lesson, with step they change that step.

    help(lila.ops.lessonEdit) lists the flags."""
    if step is not None:
        flags["step"] = step
    return ops.lessonEdit(**flags)


def accept_checks(step=None, types=None):
    """Accepts the suggested checks of one step (every step when None), only those of the given types when set."""
    d = draft()
    for chapter in d["chapters"]:
        for s in chapter["steps"]:
            if step is not None and s["id"] != step:
                continue
            for c in s["checks"]:
                if c["state"] == "suggested" and (types is None or c["type"] in types):
                    ops.lessonEdit(step=s["id"], check=c["id"], checkState="accepted")
    return draft()


def accept_targets(step=None):
    """Lets Show Me point at every recorded target of one step (every step when None)."""
    d = draft()
    for chapter in d["chapters"]:
        for s in chapter["steps"]:
            if step is not None and s["id"] != step:
                continue
            for t in s["targets"]:
                if not t["accepted"]:
                    ops.lessonEdit(step=s["id"], target=t["id"], targetAccepted=True)
    return draft()


def save(builtin=False, folder=None):
    """Saves the draft as a package in your lessons folder, or in folder. builtin=True adds it to Lila's own lessons."""
    if folder is None:
        return ops.lessonSave(builtin=builtin)
    return ops.lessonSave(builtin=builtin, dir=folder)


def rerecord(step=None, stop=False, cancel=False):
    """Re-records one draft step from its start: call with step to begin, stop=True to use the take."""
    if step is not None:
        return ops.lessonRerecord(start=True, step=step)
    return ops.lessonRerecord(stop=stop, cancel=cancel)


def run(lesson_id, fresh=False):
    """Starts (or resumes) following a lesson and returns where it stands."""
    return ops.lessonRun(start=lesson_id, fresh=fresh)


def step():
    """Where the running lesson stands: step, text, and each check's result, checked now."""
    return ops.lessonRun(check=True)


def next():
    """On to the next step, once this one passes."""
    return ops.lessonRun(next=True)


def back():
    return ops.lessonRun(back=True)


def close_enough():
    """Counts the step as done and moves on."""
    return ops.lessonRun(closeEnough=True)


def do_it():
    """Do it for me: replays the step's solution as one undo step."""
    return ops.lessonRun(doIt=True)


def chapter(index):
    """Skips to a chapter (0 based), opening its starting scene."""
    return ops.lessonRun(chapter=index)


def pause():
    return ops.lessonRun(pause=True)


def resume():
    return ops.lessonRun(resume=True)


def end():
    """Stops the running lesson, saving your scene for Resume."""
    return ops.lessonRun(stop=True)


def verify(lesson=None, health_only=False):
    """Replays every step of a lesson (the draft when None) and runs its checks: {ok, health, problems, ...}."""
    if lesson is None:
        return ops.lessonVerify(healthOnly=health_only)
    return ops.lessonVerify(lesson, healthOnly=health_only)


def replay(folder=None, time=None, checkpoint=None):
    """A take's checkpoints and markers. With time or checkpoint, it also shows the scene as it was then."""
    flags = {}
    if time is not None:
        flags["time"] = time
    if checkpoint is not None:
        flags["checkpoint"] = checkpoint
    if folder is None:
        return ops.lessonReplay(**flags)
    return ops.lessonReplay(folder, **flags)


def notes(folder=None):
    """Every author's notes on a take's timeline (the draft's take when None), by time."""
    if folder is None:
        return ops.lessonNote()
    return ops.lessonNote(folder)


def note(time, text, folder=None):
    """Adds a note at time seconds to your layer of a take's notes."""
    if folder is None:
        return ops.lessonNote(time=time, text=text)
    return ops.lessonNote(folder, time=time, text=text)


def progress(lesson_id):
    """Your progress in a lesson, by step id."""
    return ops.lessonProgress(lesson_id)


def reset(lesson_id):
    """Forgets your progress in a lesson."""
    return ops.lessonProgress(lesson_id, reset=True)
