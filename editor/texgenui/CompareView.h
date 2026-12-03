// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.
#pragma once

#include <QDialog>
#include <QImage>
#include <QPointF>
#include <QWidget>

class QLabel;

namespace texgenui {

// a TGA file as the generator's core reads it (Qt has no reader for the format); null with the reason
[[nodiscard]] QImage LoadTga( const QString & path, QString * error = nullptr );

/*
	Two pictures of one map, one over the other, parted by a line the mouse moves:

	    ┌─────────────┬──────────────┐
	    │   before    │    after     │     left of the line the first picture, right of it the
	    │             ◄►             │     second, both drawn over the same rectangle
	    └─────────────┴──────────────┘

	The wheel zooms at the cursor, a drag with the right button moves the picture, a double
	click fits it again. One picture alone is shown whole, without the line.
*/
class CompareView final : public QWidget {
	Q_OBJECT
	// for the UI tests: "512x512 | 2048x2048"
	Q_PROPERTY( QString sizes READ Sizes )

public:
	explicit CompareView( QWidget * parent = nullptr );

	void SetImages( const QImage & before, const QImage & after );
	[[nodiscard]] QString Sizes() const;

protected:
	void paintEvent( QPaintEvent * event ) override;
	void mousePressEvent( QMouseEvent * event ) override;
	void mouseMoveEvent( QMouseEvent * event ) override;
	void mouseDoubleClickEvent( QMouseEvent * event ) override;
	void wheelEvent( QWheelEvent * event ) override;
	void resizeEvent( QResizeEvent * event ) override;

private:
	void Fit();
	// where the picture is drawn, in the widget
	[[nodiscard]] QRectF Target() const;

	QImage before;
	QImage after;
	double split = 0.5; // of the widget's width
	double zoom = 1.0;	// widget pixels for one pixel of the larger picture
	QPointF origin;		// of the picture, in the widget
	QPointF lastMouse;
	bool fitted = true;
};

// A window of its own for one map: the view, and a line of what the two pictures are.
class CompareDialog final : public QDialog {
	Q_OBJECT

public:
	explicit CompareDialog( QWidget * parent = nullptr );

	void Show( const QString & title, const QImage & before, const QImage & after, const QString & beforeText, const QString & afterText );

private:
	CompareView * view;
	QLabel * caption;
};

} // namespace texgenui
