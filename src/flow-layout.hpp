#pragma once

#include <QLayout>
#include <QList>
#include <QStyle>
#include <QWidget>

#include <algorithm>

/* A row of widgets that goes on to the next line when the width runs out, like words in a text. */
class FlowLayout final : public QLayout {
public:
	explicit FlowLayout(QWidget *parent = nullptr) : QLayout(parent) { setContentsMargins(0, 0, 0, 0); }
	~FlowLayout() override
	{
		while (QLayoutItem *item = takeAt(0))
			delete item;
	}

	void addItem(QLayoutItem *item) override
	{
		items.append(item);
		invalidate();
	}
	/* Moves an item and lays the rows out again at once. */
	void move(int from, int to)
	{
		items.move(from, to);
		setGeometry(geometry());
	}
	int count() const override { return (int)items.size(); }
	QLayoutItem *itemAt(int i) const override { return items.value(i); }
	QLayoutItem *takeAt(int i) override
	{
		if (i < 0 || i >= items.size())
			return nullptr;
		QLayoutItem *item = items.takeAt(i);
		invalidate();
		return item;
	}

	bool hasHeightForWidth() const override { return true; }
	int heightForWidth(int width) const override { return arrange(QRect(0, 0, width, 0), false); }
	QSize sizeHint() const override { return minimumSize(); }
	QSize minimumSize() const override
	{
		QSize size;
		for (const QLayoutItem *item : items)
			size = size.expandedTo(item->minimumSize());
		return size;
	}
	void setGeometry(const QRect &rect) override
	{
		QLayout::setGeometry(rect);
		arrange(rect, true);
	}

private:
	/* Returns the height used; with `place` it also moves the widgets there. */
	int arrange(const QRect &rect, bool place) const
	{
		const int gap = std::max(0, spacing());
		int top = rect.y();
		int used = 0;
		qsizetype i = 0;
		while (i < items.size()) {
			/* One line: as many as fit, but at least one. */
			qsizetype end = i;
			int width = 0;
			int height = 0;
			for (; end < items.size(); ++end) {
				const QSize size = items[end]->sizeHint();
				const int wider = width + (end > i ? gap : 0) + size.width();
				if (end > i && wider > rect.width())
					break;
				width = wider;
				height = std::max(height, size.height());
			}
			int left = rect.x();
			for (; i < end; ++i) {
				const QSize size = items[i]->sizeHint();
				const QRect box(left, top + (height - size.height()) / 2, size.width(), size.height());
				const QWidget *parent = parentWidget();
				if (place)
					items[i]->setGeometry(QStyle::visualRect(
						parent ? parent->layoutDirection() : Qt::LeftToRight, rect, box));
				left += size.width() + gap;
			}
			used = top + height - rect.y();
			top += height + gap;
		}
		return used;
	}

	QList<QLayoutItem *> items;
};
