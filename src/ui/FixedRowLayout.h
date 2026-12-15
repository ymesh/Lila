#pragma once

#include "core/Export.h"

#include <QLayout>
#include <QList>

#include <utility>
#include <vector>


namespace lila::ui
{
/**
 * Lays widgets in authored rows that never rewrap, so a button keeps its place whatever the panel width. A narrower panel
 * shrinks items instead: labelled tool buttons drop to their icon (rightmost first), spin boxes and combos shrink to their
 * minimum. Hidden items keep their slot. A stretch takes what a row has left over, as in a QHBoxLayout.
 *
 * With columns set, every item sits in a uniform cell and rows wrap at that count, so buttons line up across rows; the
 * cells share the panel's width. Every cell keeps room for an option box. A panel too narrow for that many labelled
 * cells wraps the grid at fewer columns, down to one; only then do labels drop to their icons.
 */
class LILA_UI_API FixedRowLayout : public QLayout
{
public:
    explicit FixedRowLayout(int columns = 0, int spacing = 4);
    ~FixedRowLayout() override;

    /** The next item starts a new row. */
    void endRow();
    /** A fixed gap in the row. */
    void addSpacing(int width);
    /** A gap that takes the row's spare width. */
    void addStretch();

    void addItem(QLayoutItem* item) override;
    int count() const override;
    QLayoutItem* itemAt(int index) const override;
    QLayoutItem* takeAt(int index) override;
    Qt::Orientations expandingDirections() const override;
    QSize minimumSize() const override;
    QSize sizeHint() const override;
    bool hasHeightForWidth() const override;
    int heightForWidth(int width) const override;
    void setGeometry(const QRect& rect) override;

private:
    struct Entry
    {
        QLayoutItem* item;
        int row;
        int column;
    };
    int rowCount() const;
    int rowHeight(int row) const;
    void arrangeGrid(const QRect& area);
    void arrangeRow(int row, int y, const QRect& area);
    int gridSlot() const;
    int gridCell(bool full) const;
    int gridHeight() const;
    /** The grid's columns in a content width of `width`: as many labelled cells as fit, 1 to the columns set. */
    int gridColumns(int width) const;
    /** Each item's row and column in a grid `columns` wide, keeping endRow breaks. */
    std::vector<std::pair<int, int>> gridPlaces(int columns) const;
    int gridHeight(int columns) const;

    QList<Entry> mItems;
    int mColumns;
    bool mBreak = false;
};
} // namespace lila::ui
