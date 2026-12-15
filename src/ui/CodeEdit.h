#pragma once

#include "core/Export.h"

#include <QWidget>

#include <string>

class QKeyEvent;
class QLabel;
class QPlainTextEdit;
class QPushButton;

namespace lila::ui
{
class CodeEditor;

/**
 * A box for source code: Wrangle snippets, Slang, Python. Edits are sent on Apply or Ctrl+Enter, never per keystroke or
 * pause, because each one recompiles. Escape restores the applied text. It grows with its text up to a limit.
 */
class LILA_UI_API CodeEdit : public QWidget
{
    Q_OBJECT

public:
    enum class Language
    {
        Plain,  // monospace only
        Python, // the Script Editor's editor: highlighting, line numbers, editing keys and completion
    };

    explicit CodeEdit(QWidget* parent = nullptr, int lines = 6, Language language = Language::Plain);

    /** Shows a value without applying it; ignored while there are unapplied edits. */
    void showText(const std::string& text);
    std::string text() const;
    void setReadOnly(bool readOnly);
    /** A line under the box saying why the code failed; empty hides it. */
    void setError(const QString& error);

    /**
     * Unapplied edits are kept under key, so a panel rebuilt under the box, or selecting another node and coming back,
     * doesn't lose them. Call after showText: a draft is restored only over the text it was written from.
     */
    void setDraftKey(const QString& key);
    static void clearDrafts();

    /** The Python editor, or null for Plain. */
    CodeEditor* python() const { return mPython; }

Q_SIGNALS:
    void applied(const QString& text);

protected:
    bool eventFilter(QObject* watched, QEvent* e) override;

private:
    bool handleKey(QKeyEvent* k);
    void onTextChanged();
    void fitHeight();
    void apply();

    QPlainTextEdit* mEdit = nullptr;
    CodeEditor* mPython = nullptr;
    QPushButton* mApply = nullptr;
    QLabel* mError = nullptr;
    QString mApplied;
    QString mDraftKey;
    int mMinLines;
};
} // namespace lila::ui
