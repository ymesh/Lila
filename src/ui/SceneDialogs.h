#pragma once

#include "core/Export.h"

#include "io/Examples.h"
#include "io/Samples.h"
#include "io/Recovery.h"
#include "ui/WelcomeNews.h"

#include <QDialog>
#include <QElapsedTimer>
#include <QPointer>
#include <QSet>

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <vector>

class QCheckBox;
class QHBoxLayout;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;
class QVBoxLayout;

namespace lila::ui
{
LILA_UI_API void openCrashReport(const std::filesystem::path& dir);
LILA_UI_API void openCrashFolder(const std::filesystem::path& dir);
/** Puts report.txt on the clipboard. */
LILA_UI_API void copyCrashReport(const std::filesystem::path& dir);

/**
 * After a crash: what crashed (with the report a click away) when crashReport is set, and the scenes with newer
 * autosaves or emergency saves, with what to do with the selected one.
 */
class LILA_UI_API RecoveryDialog : public QDialog
{
    Q_OBJECT

public:
    enum class Choice
    {
        Discard,
        Recover,
        OpenSaved,
    };

    RecoveryDialog(const std::vector<io::recovery::Candidate>& candidates, const std::filesystem::path& crashReport, QWidget* parent);

    Choice choice() const { return mChoice; }
    /** The candidate the choice applies to; only when there are candidates. */
    const io::recovery::Candidate& selected() const;

private:
    void finish(Choice c);

    std::vector<io::recovery::Candidate> mCandidates;
    QTreeWidget* mList = nullptr;
    QPushButton* mOpenSaved = nullptr;
    Choice mChoice = Choice::Discard;
};

inline constexpr const char* kShowWelcomePref = "/startup/showWelcome";
/** Which Legendary supporter the welcome screen names next. */
inline constexpr const char* kCreditsRotationPref = "/startup/creditsRotation";
/** The recent scenes on their own at startup, when the welcome dialog is off. */
inline constexpr const char* kShowRecentPref = "/startup/showDialog";

/**
 * The frameless startup picker. welcome: the title and Essentials button over two zones, New Scene, Open and the recent
 * scenes down the left, the latest news over the samples and examples on the right; otherwise the recent scenes alone.
 * Enter or double-click opens, Esc dismisses from any of the app's windows; a click outside also dismisses the recent
 * scenes alone, not the welcome.
 */
class LILA_UI_API StartupDialog : public QDialog
{
    Q_OBJECT

public:
    struct Hooks
    {
        std::function<void(const std::filesystem::path&)> open; // empty path = browse
        std::function<void(const io::examples::Example&)> openExample;
        std::function<void(const io::samples::Sample&)> openSample; // an installed sample
        std::function<bool()> mayReplaceScene;                       // asks to discard unsaved changes
        std::function<void()> newScene;
    };

    StartupDialog(Hooks hooks, bool welcome, QWidget* parent);

    /** Centered on the screen parent is on. */
    void present();

protected:
    bool eventFilter(QObject* obj, QEvent* e) override;
    void resizeEvent(QResizeEvent* e) override;

private:
    void openSelected(QTreeWidget* list);
    void openExampleSelected();
    void openSampleSelected();
    void showRecentMenu(const QPoint& at);
    void showExampleMenu(QListWidget* list, const QPoint& at);
    /** Moves a downloaded sample to the trash, with every sample sharing its download, and badges them for download again. */
    void trashSample(size_t index);
    /** Drops the scene from the recent files pref and the list. */
    void removeRecent(QTreeWidgetItem* item);
    /**
     * The middle column: two news cards, opening on the page with the newest item not yet seen, and under them the
     * showcase entry shown fewest times, or a placeholder while the feed has none running.
     */
    void showNews(const std::vector<news::Item>& items);
    /** Shows the page of news items starting at mNewsShown. */
    void showNewsItem();
    /** Hides the second news card when the column is too short for it, so the changelog is never cut off. */
    void fitNews();
    QWidget* makeShowcasePlaceholder();
    /** The examples list's width for that many cards across. */
    int examplesWidth(int across) const;
    /** The highlighted example, in whichever group holds it; null when none is. */
    QListWidgetItem* currentExample() const;

    Hooks mHooks;
    QWidget* mNews = nullptr;
    QVBoxLayout* mNewsBand = nullptr;
    QPointer<QWidget> mNewsCard;
    QPointer<QWidget> mNewsCard2;
    QVBoxLayout* mMiddle = nullptr;
    QPointer<QWidget> mShowcaseCard;
    std::vector<std::string> mSeenBefore;
    bool mSeenLoaded = false;
    std::string mShowcaseId;
    std::vector<news::Item> mNewsItems;
    size_t mNewsShown = 0;
    QTreeWidget* mList = nullptr;
    /** The welcome column's example groups, in order. */
    std::vector<QListWidget*> mExampleLists;
    std::vector<io::examples::Example> mExampleList;
    std::vector<io::samples::Sample> mSampleList;
    QElapsedTimer mReclaimFocus;
    bool mWelcome = false;
};

/**
 * File > Versions: everything Lila and source control kept of one scene. Opening a version leaves the dialog up, still
 * listing that scene, and unsaved work it replaces becomes a row to come back to. Closes when another scene opens.
 */
class LILA_UI_API VersionsDialog : public QDialog
{
    Q_OBJECT

public:
    struct Hooks
    {
        /** A version replaced the scene. */
        std::function<void()> opened;
        std::function<void(const QString& label)> restored;
    };

    VersionsDialog(const std::filesystem::path& scene, Hooks hooks, QWidget* parent);
    ~VersionsDialog() override;

    const std::filesystem::path& scene() const { return mScene; }

private:
    void populate();
    void markRows();
    void refreshButtons();
    void fetchRevisions();
    QString selectedKey() const;
    QTreeWidgetItem* rowFor(const QString& key) const;
    void act(const QString& key, bool restore);
    void load(const std::filesystem::path& file, const QString& key, bool restore, const QString& label);
    void restored(const QString& label);
    /** Writes the open scene as an "unsaved" version when nothing on disk holds it. */
    void keepWork();
    bool needsKeeping() const;
    void closeIfOtherScene();
    void sceneSaved();

    std::filesystem::path mScene;
    Hooks mHooks;
    QTreeWidget* mList = nullptr;
    QPushButton* mBack = nullptr;
    QPushButton* mOpen = nullptr;
    QPushButton* mRestore = nullptr;
    nlohmann::json mRevisions = nlohmann::json::array();
    /** Rows are known by their file's path, "revision:" and the revision, or "current" for work not on disk yet. */
    QString mOpenKey;
    /** What Go Back returns to. */
    QString mHome;
    /** mHome is unsaved work on the scene itself, so it comes back as that scene and not as a version. */
    bool mHomeUnsavedInPlace = false;
    QSet<QString> mViewed;
    std::vector<uint64_t> mSubscriptions;
    bool mBusy = false;
};
} // namespace lila::ui
