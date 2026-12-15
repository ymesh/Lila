lila_module(lila_rigmath Scene
    Builder.h
    Easing.h
    Expressions.cpp
    Expressions.h
    MathMatrix.cpp
    MathMisc.cpp
    MathNodes.cpp
    MathNodes.h
    MathRamp.cpp
    MathRotation.cpp
    MathScalar.cpp
    MathVector.cpp
    PythonExpression.cpp
    PythonExpression.h)
target_link_libraries(lila_rigmath PUBLIC lila_scene lila_gn)
