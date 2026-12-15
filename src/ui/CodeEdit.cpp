#include "ui/CodeEdit.h"

#include "ui/Theme.h"
#include "ui/editor/CodeEditor.h"

#include <QHash>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>

#include <algorithm>

namespace lila::ui
{
namespace
{
constexpr int kMaxLines = 24;

struct CodeDraft
{
    QString from, text;
    int cursor = 0;
};

QHash<QString, CodeDraft>& codeDrafts()
{
    static QHash<QString, CodeDraft> d;
    return d;
}
} // namespace

CodeEdit::CodeEdit(QWidget* parent, int lines, Language language) : QWidget(parent), mMinLines(lines)
{
    auto* v = new QVBoxLayout(this);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(2);
    if (language == Language::Python)
    {
        mPython = new CodeEditor(this);
        mPython->setEditorFont(monoFont());
        // Ctrl+Enter applies; without this Shift+Enter would ask to run a line.
        mPython->hostOwnsRunKeys = true;
        mPython->hostKeyHandler = [this](QKeyEvent* k) { return handleKey(k); };
        mEdit = mPython;
    }
    else
    {
        mEdit = new QPlainTextEdit(this);
        mEdit->setFont(monoFont());
        mEdit->setLineWrapMode(QPlainTextEdit::NoWrap);
        mEdit->setTabStopDistance(4 * mEdit->fontMetrics().horizontalAdvance(' '));
        mEdit->installEventFilter(this);
    }
    mError = new QLabel(this);
    mError->setObjectName("codeError");
    mError->setTextFormat(Qt::PlainText);
    mError->setWordWrap(true);
    mError->setTextInteractionFlags(Qt::TextSelectableByMouse);
    mError->hide();
    mApply = new QPushButton("Apply", this);
    mApply->setToolTip("Recompile with this code (Ctrl+Enter)");
    mApply->setEnabled(false);
    connect(mEdit, &QPlainTextEdit::textChanged, this, &CodeEdit::onTextChanged);
    connect(mEdit, &QPlainTextEdit::blockCountChanged, this, &CodeEdit::fitHeight);
    connect(mApply, &QPushButton::clicked, this, &CodeEdit::apply);
    v->addWidget(mEdit);
    auto* foot = new QHBoxLayout;
    foot->setContentsMargins(0, 0, 0, 0);
    foot->addWidget(mError, 1);
    foot->addStretch();
    foot->addWidget(mApply, 0, Qt::AlignTop);
    v->addLayout(foot);
    fitHeight();
}

void CodeEdit::fitHeight()
{
    const int lines = std::clamp(mEdit->blockCount() + 1, mMinLines, std::max(mMinLines, kMaxLines));
    mEdit->setMinimumHeight(mEdit->fontMetrics().lineSpacing() * lines + 8);
}

void CodeEdit::onTextChanged()
{
    const QString now = mEdit->toPlainText();
    const bool edited = !mEdit->isReadOnly() && now != mApplied;
    mApply->setEnabled(edited);
    if (mDraftKey.isEmpty())
        return;
    if (edited)
        codeDrafts()[mDraftKey] = {mApplied, now, mEdit->textCursor().position()};
    else
        codeDrafts().remove(mDraftKey);
}

void CodeEdit::showText(const std::string& text)
{
    QString t = QString::fromStdString(text);
    const bool same = t == mEdit->toPlainText();
    if (mApply->isEnabled() && !same)
        return;
    mApplied = t;
    if (same)
    {
        // Another panel's box applied the edits this one was holding.
        onTextChanged();
        return;
    }
    mEdit->setPlainText(t);
}

std::string CodeEdit::text() const { return mEdit->toPlainText().toStdString(); }

void CodeEdit::setReadOnly(bool readOnly)
{
    mEdit->setReadOnly(readOnly);
    mApply->setVisible(!readOnly);
}

void CodeEdit::setError(const QString& error)
{
    mError->setText(error);
    mError->setVisible(!error.isEmpty());
}

void CodeEdit::setDraftKey(const QString& key)
{
    mDraftKey = key;
    auto it = codeDrafts().find(key);
    if (it == codeDrafts().end() || mEdit->isReadOnly())
        return;
    const CodeDraft draft = *it;
    if (draft.from != mApplied)
    {
        codeDrafts().erase(it);
        return;
    }
    mEdit->setPlainText(draft.text);
    QTextCursor c = mEdit->textCursor();
    c.setPosition(std::min(draft.cursor, int(draft.text.size())));
    mEdit->setTextCursor(c);
}

void CodeEdit::clearDrafts() { codeDrafts().clear(); }

bool CodeEdit::handleKey(QKeyEvent* k)
{
    if ((k->key() == Qt::Key_Return || k->key() == Qt::Key_Enter) && (k->modifiers() & Qt::ControlModifier))
    {
        apply();
        return true;
    }
    if (k->key() == Qt::Key_Escape && mApply->isEnabled())
    {
        mEdit->setPlainText(mApplied);
        return true;
    }
    return false;
}

bool CodeEdit::eventFilter(QObject* watched, QEvent* e)
{
    if (watched == mEdit && e->type() == QEvent::KeyPress && handleKey(static_cast<QKeyEvent*>(e)))
        return true;
    return QWidget::eventFilter(watched, e);
}

void CodeEdit::apply()
{
    QString t = mEdit->toPlainText();
    mApply->setEnabled(false);
    if (t == mApplied || mEdit->isReadOnly())
        return;
    mApplied = t;
    codeDrafts().remove(mDraftKey);
    Q_EMIT applied(t);
}
} // namespace lila::ui
