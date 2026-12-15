#include "ui/AgentSetup.h"

#include "core/PrefStore.h"
#include "core/Workspace.h"
#include "mcp/AgentIntegration.h"
#include "mcp/McpServer.h"
#include "ui/Actions.h"

#include <QApplication>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QMainWindow>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

namespace lila::ui::agentSetup
{
namespace
{
QString native(const std::filesystem::path& p)
{
    std::u8string s = p.u8string();
    return QString::fromUtf8(reinterpret_cast<const char*>(s.data()), qsizetype(s.size()));
}

/** The status bar's MCP toggle mirrors the server; it has no listener of its own. */
void syncMcpButton()
{
    for (QWidget* top : QApplication::topLevelWidgets())
        if (qobject_cast<QMainWindow*>(top))
            for (QToolButton* b : top->findChildren<QToolButton*>())
                if (b->text() == "MCP" && b->isCheckable())
                {
                    QSignalBlocker block(b);
                    b->setChecked(mcp::Server::get().running());
                }
}

bool dialogShowing = false;

/** Runs the dialog; true when the user chose Set Up. */
bool run(QWidget* parent, bool firstTime)
{
    Workspace& ws = Workspace::get();
    if (!ws.isOpen())
    {
        QMessageBox::information(parent, "Agent Integration", "Open a workspace folder first (File > Open Folder).");
        return false;
    }
    if (dialogShowing)
        return false;
    dialogShowing = true;
    struct Reset
    {
        ~Reset() { dialogShowing = false; }
    } reset;

    QDialog dlg(parent);
    dlg.setWindowTitle("Agent Integration");
    auto* layout = new QVBoxLayout(&dlg);
    const std::filesystem::path root = mcp::agents::setupRoot(ws.root());
    auto* intro = new QLabel(QString("Coding agents can drive Lila through its MCP server: model with Lila's commands, build node "
                                     "setups, look at the viewport and check their work.<br><br>"
                                     "Set this up for <b>%1</b>?")
                                 .arg(native(root).toHtmlEscaped()));
    intro->setWordWrap(true);
    layout->addWidget(intro);

    bool mcpOff = !mcp::Server::get().running();
    auto* mcpOn = new QCheckBox("Turn on MCP server");
    mcpOn->setToolTip("Lila's MCP server listens on localhost only.");
    mcpOn->setChecked(true);
    mcpOn->setVisible(mcpOff);
    layout->addWidget(mcpOn);

    const mcp::agents::SetupOptions detected = mcp::agents::detectAgents(root);
    auto* agentsLabel = new QLabel("<b>Agents</b>");
    layout->addSpacing(8);
    layout->addWidget(agentsLabel);
    auto* grid = new QGridLayout;
    grid->setHorizontalSpacing(24);
    std::vector<std::pair<mcp::agents::Agent, QCheckBox*>> boxes;
    for (const mcp::agents::AgentInfo& a : mcp::agents::agentList())
    {
        auto* box = new QCheckBox(a.label);
        QString tip = QString("Writes %1, a Lila section in %2 and Lila's skills in %3.").arg(a.serverFile, a.instructionFile, a.skillDir);
        if (a.id == mcp::agents::Agent::Claude)
            tip += " Also covers DeepSeek models run inside Claude Code.";
        else if (a.id == mcp::agents::Agent::Copilot)
            tip += " Claude Code reads the same .mcp.json, and it works for both.";
        box->setToolTip(tip);
        box->setChecked(detected.has(a.id));
        const int i = int(boxes.size());
        grid->addWidget(box, i / 2, i % 2);
        boxes.push_back({a.id, box});
    }
    layout->addLayout(grid);

    auto* note = new QLabel("Files go in the project root (the folder with .git or the .uproject) and are not added to source "
                            "control. The token is read from Lila's settings when the agent connects, never written. Lila's "
                            "sections in CLAUDE.md and AGENTS.md are marked blocks; your text is left alone.");
    note->setWordWrap(true);
    note->setEnabled(false);
    layout->addSpacing(8);
    layout->addWidget(note);

    auto* buttons = new QDialogButtonBox;
    QPushButton* ok = buttons->addButton("Set Up", QDialogButtonBox::AcceptRole);
    buttons->addButton(firstTime ? "Not for This Workspace" : "Cancel", QDialogButtonBox::RejectRole);
    ok->setDefault(true);
    auto syncOk = [ok, boxes] {
        ok->setEnabled(std::any_of(boxes.begin(), boxes.end(), [](const auto& b) { return b.second->isChecked(); }));
    };
    for (const auto& b : boxes)
        QObject::connect(b.second, &QCheckBox::toggled, &dlg, syncOk);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    layout->addWidget(buttons);
    dlg.resize(560, dlg.sizeHint().height());
    if (dlg.exec() != QDialog::Accepted)
        return false;

    QStringList report;
    if (mcpOff && mcpOn->isChecked())
    {
        PrefStore::get().set("general", "/mcp/enabled", true);
        if (mcp::Server::get().start(mcp::portFromPrefs(), mcp::tokenFromPrefs()))
            report << "MCP server on at " + QString::fromStdString(mcp::Server::get().url());
        else
            report << "MCP server could not start (port in use?)";
        syncMcpButton();
    }
    mcp::agents::SetupOptions o;
    o.agents.clear();
    for (const auto& b : boxes)
        if (b.second->isChecked())
            o.agents.push_back(b.first);
    o.port = mcp::Server::get().running() ? mcp::Server::get().port() : mcp::portFromPrefs();
    mcp::agents::SetupResult r = mcp::agents::setUp(root, o);
    for (const std::string& f : r.written)
        report << "Wrote " + QString::fromUtf8(f.c_str());
    for (const std::string& e : r.errors)
        report << "Failed: " + QString::fromUtf8(e.c_str());
    const bool failed = !r.errors.empty();
    report << "" << "Lila must be running with its MCP server on. Start the agent in the project (restart it if it is open):";
    using mcp::agents::Agent;
    if (o.has(Agent::Claude) || o.has(Agent::Copilot) || o.has(Agent::Cursor))
        report << "Claude Code, Copilot, Cursor: approve the 'lila' server when asked.";
    if (o.has(Agent::Codex))
        report << "Codex: trust the project when asked. Codex reads .codex/config.toml only in trusted projects.";
    if (o.has(Agent::DeepSeek))
        report << "DeepSeek Harness: dsh web --patch .dsh/lila.patch.yml";
    if (!failed)
        QMessageBox::information(parent, "Agent Integration", report.join("\n"));
    else
        QMessageBox::warning(parent, "Agent Integration", report.join("\n"));
    return true;
}
} // namespace

void open(QWidget* parent)
{
    if (run(parent, false))
        mcp::agents::setWorkspaceState(Workspace::get().root(), "done");
}

void maybePrompt(QWidget* parent)
{
    Workspace& ws = Workspace::get();
    if (!ws.isOpen() || !PrefStore::get().value<bool>("general", "/agents/promptOnTerminal", true))
        return;
    if (!mcp::agents::workspaceState(ws.root()).empty())
        return;
    // After the terminal is up, so the dialog never sits in front of a half-built panel.
    QTimer::singleShot(400, parent, [parent] {
        Workspace& w = Workspace::get();
        if (!w.isOpen() || !mcp::agents::workspaceState(w.root()).empty())
            return;
        bool done = run(parent, true);
        mcp::agents::setWorkspaceState(w.root(), done ? "done" : "declined");
    });
}

void registerActions()
{
    actions::add({"help.agentSetup", "Set Up Agent Integration...", "Help", [] { open(QApplication::activeWindow()); }, nullptr,
                  "Let coding agents (Claude Code, Codex, Copilot, Cursor, Gemini CLI and others) drive Lila: MCP server, agent config, "
                  "CLAUDE.md/AGENTS.md instructions and Lila's skills."});
}
} // namespace lila::ui::agentSetup
