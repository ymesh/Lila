lila_module(lila_learn Scene
    Authoring.cpp Authoring.h
    Checks.cpp Checks.h
    Compat.cpp Compat.h
    Ghosts.cpp Ghosts.h
    LearnCommands.cpp LearnCommands.h
    Lesson.cpp Lesson.h
    Library.cpp Library.h
    Progress.cpp Progress.h
    Recorder.cpp Recorder.h
    Replay.cpp Replay.h
    Runner.cpp Runner.h
    Tokens.cpp Tokens.h
    Verify.cpp Verify.h)

target_link_libraries(lila_learn PUBLIC lila_scene lila_io lila_uv lila_stream)
