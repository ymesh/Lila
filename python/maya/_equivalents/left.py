"""Why the commands with no exact equivalent stay on maya.cmds, as the report says it."""

from maya._registry import entry, remark


def known(*names):
    return [n for n in names if entry(n) is not None]


remark("Maya's windows are addressed by path names and laid out its own way. Rebuild the window with PySide6 or lila.ui", *known(
    "window", "showWindow", "deleteUI", "columnLayout", "rowLayout", "rowColumnLayout", "formLayout", "frameLayout", "tabLayout", "scrollLayout",
    "paneLayout", "gridLayout", "flowLayout", "setParent", "button", "text", "textField", "separator", "checkBox", "radioButton", "radioCollection",
    "intField", "floatField", "scrollField", "intSlider", "floatSlider", "optionMenu", "textScrollList", "iconTextButton", "symbolButton", "image",
    "textFieldGrp", "textFieldButtonGrp", "intFieldGrp", "floatFieldGrp", "intSliderGrp", "floatSliderGrp", "checkBoxGrp", "radioButtonGrp",
    "optionMenuGrp", "colorSliderGrp", "progressBar", "treeView", "iconTextCheckBox", "iconTextRadioButton", "iconTextStaticLabel", "symbolCheckBox",
    "picture", "canvas", "control", "layout", "windowPref", "lsUI", "objectTypeUI", "setFocus", "renameUI", "menuBarLayout", "textFieldButtonGrp"))
remark("Maya's menus and shelves are addressed by path names. Lila's are made with lila.ui.add_menu_item and add_shelf", *known(
    "menuItem", "menu", "popupMenu", "shelfButton", "shelfLayout", "saveAllShelves", "shelfTabLayout"))
remark("Lila's undo and redo raise when nothing is left or a chunk is open, where Maya warns or reverts the chunk", *known("undo", "redo"))
remark("Lila has no message box of its own. Use PySide6's QMessageBox or QInputDialog", *known("confirmDialog", "promptDialog", "layoutDialog"))
remark("Lila has no file dialog of its own. Use PySide6's QFileDialog", *known("fileDialog2", "fileDialog"))
remark("Lila's panels are docks, found through lila.ui", *known("workspaceControl", "dockControl", "getPanel", "modelPanel", "modelEditor", "outlinerPanel", "outlinerEditor",
                                                              "scriptedPanel", "channelBox"))
remark("it is Maya's own message on the screen, which Lila has none of", *known("inViewMessage", "headsUpMessage", "headsUpDisplay", "helpLine", "progressWindow", "waitCursor"))
remark("Maya keeps these settings in its own store. Moving them to lila.prefs would lose what users have saved", *known("optionVar"))
remark("it asks what Maya is, or where its folders are", *known("about", "internalVar", "workspace"))
remark("Lila has no plug-ins to load. The call can go once nothing runs in Maya", *known("loadPlugin", "unloadPlugin", "pluginInfo"))
remark("a job has a number, a parent and conditions that lila.events doesn't", *known("scriptJob", "condition", "isTrue"))
remark("Lila lists a mesh and its shape as one object, and gives an empty list where Maya gives None", *known("listRelatives", "listHistory"))
remark("Lila names the helper nodes, shapes and array elements of a connection differently, and gives an empty list where Maya gives None", *known("listConnections", "connectionInfo", "isConnected"))
remark("Lila lists its own attributes, whole vectors at a time", *known("listAttr", "attributeQuery"))
remark("Lila keeps a channel's keys with other tangents, names and values left behind", *known("setKeyframe", "cutKey", "copyKey", "pasteKey", "keyTangent", "selectKey", "scaleKey", "findKeyframe",
                                                                                         "bakeResults", "setInfinity"))
remark("Lila names constraints and lists them differently, and selects what they hold", *known("parentConstraint", "pointConstraint", "orientConstraint", "aimConstraint", "scaleConstraint",
                                                                                          "poleVectorConstraint"))
remark("Lila numbers and names what it makes differently", *known("polyCube", "polySphere", "polyCylinder", "polyPlane", "polyCone", "polyTorus", "polyPipe", "circle", "curve", "camera"))
remark("Maya makes a joint under the selected one and sets more of it", *known("joint", "ikHandle"))
remark("Lila has the same tool with other options and results", *known("skinCluster", "skinPercent", "copySkinWeights", "blendShape", "deltaMush", "cluster", "lattice", "nonLinear", "softMod"))
remark("Lila measures it from other pivots", *known("makeIdentity", "matchTransform", "exactWorldBoundingBox", "pointPosition"))
remark("Lila has no current namespace. A name carries its own", *known("namespace", "namespaceInfo"))
remark("a script may be text in either language, and runs when Maya is idle", *known("evalDeferred"))
remark("Lila's references are listed another way", *known("referenceQuery"))
