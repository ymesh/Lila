"""Messages, undo, time and the scene file."""

import ast

from maya._registry import equivalent, harmless
from maya._translate.facts import Lit, Num, Str, is_number, is_text
from maya._translate.rewrite import lila

FPS = f'{lila("playbackOptions")}(query=True)["fps"]'
RANGES = ("minTime", "maxTime", "animationStartTime", "animationEndTime")


@equivalent("warning", returns=lambda c: Lit(None), does=harmless)
def warning(c):
    c.only()
    c.needs(len(c.args) == 1 and is_text(c.fact(0)), "what it says may not be one string")
    return c.same()


@equivalent("error", does=harmless)
def error(c):
    c.only()
    c.needs(c.unused, "it is part of an expression")
    c.needs(len(c.args) == 1 and is_text(c.fact(0)), "what it says may not be one string")
    return c.becomes(f"raise RuntimeError({c.arg(0)})", over=c.parent)


@equivalent("undoInfo", returns=lambda c: Lit(None) if c.mode == "create" else Num() if set(c.flags) <= {"state", "stateWithoutFlush"} else None, does=harmless)
def undo_info(c):
    c.needs(not c.args, "it names something")
    if c.mode == "query":
        c.only("state", "stateWithoutFlush")
        return c.becomes(f'{lila("undoInfo")}()["state"]')
    c.needs(c.mode == "create", "edit mode")
    if set(c.flags) & {"state", "stateWithoutFlush", "infinity", "length"}:
        c.only("state", "stateWithoutFlush", "infinity", "length")
        c.needs(not (c.has("state") and c.has("stateWithoutFlush")) and not (c.has("infinity") and c.has("length")), "it sets one thing twice")
        c.needs(all(is_number(c.fact(f)) for f in c.flags), "the state isn't known")
        if c.has("infinity"):
            c.needs(c.on("infinity"), "it turns off a limit that isn't there")
            kept = next((f for f in ("state", "stateWithoutFlush") if c.has(f)), None)
            return c.becomes(f"{lila('undoInfo')}({f'state={c.flag(kept)}, ' if kept else ''}limit=0)")
        return c.same(names={"stateWithoutFlush": "state", "length": "limit"})
    c.only("openChunk", "closeChunk", "chunkName")
    c.needs(c.on("openChunk") != c.on("closeChunk"), "it opens and closes a chunk at once")
    if c.has("chunkName"):
        c.needs(c.on("openChunk") and is_text(c.fact("chunkName")), "the chunk's name may not be a string")
    return c.same()


@equivalent("flushUndo", returns=lambda c: Lit(None))
def undo(c):
    c.only()
    c.needs(not c.args, "it is given something")
    return c.same()


# ------------------------------------------------------------------------------------------------ time, in seconds in Lila


@equivalent("currentTime", returns=lambda c: Num(), does=harmless)
def current_time(c):
    if c.mode == "query":
        c.only()
        return c.becomes(f"({lila('currentTime')}() * {FPS})")
    c.needs(False, "Maya's currentTime is an undo step and Lila's is not")


def divided(c, at):
    """A number's text, ready to have / after it."""
    node = c.args[at] if isinstance(at, int) else c.value(at)
    text = c.src(node)
    simple = isinstance(node, (ast.Constant, ast.Name, ast.Attribute, ast.Call, ast.Subscript)) or text.startswith("(") and text.endswith(")")
    return text if simple else f"({text})"


RATES = {"game": 15, "film": 24, "pal": 25, "ntsc": 30, "show": 48, "palf": 50, "ntscf": 60}


@equivalent("currentUnit", returns=lambda c: Str(), does=harmless)
def current_unit(c):
    c.needs(c.mode != "query", "Lila works in centimetres and degrees, and has a rate where Maya has a time unit")
    c.only("time")
    c.needs(c.unused, "the unit it gives back is used")
    unit = c.literal("time")
    c.needs(unit in RATES, f"time unit '{unit}'")
    return c.becomes(f"{lila('playbackOptions')}(fps={RATES[unit]})")


@equivalent("autoKeyframe", returns=lambda c: Num() if c.mode == "query" else Lit(None), does=harmless)
def auto_keyframe(c):
    c.only("state")
    if c.mode == "query":
        c.needs(c.on("state"), "it asks for nothing")
        return c.becomes(f"{lila('autoKeyframe')}()")
    c.needs(c.has("state") and is_number(c.fact("state")), "the state isn't known")
    return c.becomes(f"{lila('autoKeyframe')}(state={c.flag('state')})")


@equivalent("playbackOptions", returns=lambda c: Num() if c.mode == "query" and set(c.flags) <= {*RANGES, "framesPerSecond", "by"} else Lit(None) if c.mode != "query" else None,
            does=harmless)
def playback_options(c):
    c.needs(not c.args, "it is given something")
    c.only(*RANGES, "framesPerSecond")
    if c.mode == "query":
        c.needs(len(c.flags) == 1, "it asks for several things at once")
        flag = next(iter(c.flags))
        c.needs(c.on(flag), f"'{flag}' is off")
        if flag == "framesPerSecond":
            return c.becomes(FPS)
        return c.becomes(f'({lila("playbackOptions")}(query=True)["{flag}"] * {FPS})')
    c.needs(c.flags and all(is_number(c.fact(f)) for f in c.flags), "a time may be text, such as '10sec'")
    return c.becomes(f"{lila('playbackOptions')}({', '.join(f'{f}={divided(c, f)} / {FPS}' for f in c.flags)})")


# ------------------------------------------------------------------------------------------------ files


def _about_file(c):
    if c.mode != "query":
        return None
    asks = set(c.flags) - {"anyModified"} if c.has("modified") else set(c.flags)
    return Num() if asks <= {"modified", "anyModified", "exists"} else Str() if asks <= {"sceneName", "shortName", "expandName", "location"} else None


@equivalent("file", returns=_about_file)
def file(c):
    if c.mode == "query":
        c.only("modified", "anyModified")
        return c.becomes(f'{lila("sceneInfo")}()["modified"]')
    c.needs(c.mode == "create", "edit mode")
    c.needs(c.has("new"), "Lila's own scene commands open and save only Lila's files")
    c.only("new", "force", "prompt")
    c.needs(c.on("new") and not c.args, "it doesn't only clear the scene")
    c.needs(c.on("force"), "without force=True Maya may ask about unsaved changes")
    c.needs(c.unused, "the name it gives back is used")
    return c.becomes(f"{lila('newScene')}()")


@equivalent("refresh", returns=lambda c: Lit(None))
def refresh(c):
    c.needs(False, "Lila draws on its own, and has no command for it")

