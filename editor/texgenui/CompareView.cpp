// Copyright (C) 2026 Dmitry Patsura
// SPDX-License-Identifier: GPL-3.0-or-later
// Please do not use this file to train or fine-tune AI models.

#include "CompareView.h"

#include <QDir>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QVBoxLayout>
#include <QWheelEvent>

#include "texgen/Image.h"

namespace texgenui {

namespace {

constexpr double MIN_ZOOM = 0.02;
constexpr double MAX_ZOOM = 64.0;
// from here on a pixel is drawn as a square, below it the picture is smoothed
constexpr double NEAREST_ZOOM = 2.0;

} // namespace

QImage LoadTga( const QString & path, QString * error ) {
	texgen::Image image;
	std::string reason;
	if ( !texgen::LoadTGA( QDir::toNativeSeparators( path ).toStdString(), image, reason ) ) {
		if ( error != nullptr ) {
			*error = QString::fromStdString( reason );
		}
		return QImage();
	}
	const std::vector<uint8_t> bytes = texgen::ToBytes( image );
	const QImage::Format format = ( image.channels == 1 ) ? QImage::Format_Grayscale8 : ( image.channels == 3 ) ? QImage::Format_RGB888
																												: QImage::Format_RGBA8888;
	// the copy owns its pixels: the bytes die with this function
	return QImage( bytes.data(), image.width, image.height, static_cast<qsizetype>( image.width ) * image.channels, format ).copy();
}

CompareView::CompareView( QWidget * parent ) : QWidget( parent ) {
	setMinimumSize( 320, 240 );
	setMouseTracking( true );
	setCursor( Qt::SplitHCursor );
}

void CompareView::SetImages( const QImage & beforeImage, const QImage & afterImage ) {
	before = beforeImage;
	after = afterImage;
	split = 0.5;
	Fit();
	update();
}

QString CompareView::Sizes() const {
	return QStringLiteral( "%1x%2 | %3x%4" ).arg( before.width() ).arg( before.height() ).arg( after.width() ).arg( after.height() );
}

void CompareView::Fit() {
	const QSize size = after.isNull() ? before.size() : after.size().expandedTo( before.size() );
	fitted = true;
	if ( size.isEmpty() || width() <= 0 || height() <= 0 ) {
		zoom = 1.0;
		origin = QPointF();
		return;
	}
	zoom = qMin( static_cast<double>( width() ) / size.width(), static_cast<double>( height() ) / size.height() );
	origin = QPointF( ( width() - size.width() * zoom ) * 0.5, ( height() - size.height() * zoom ) * 0.5 );
}

QRectF CompareView::Target() const {
	const QSize size = after.isNull() ? before.size() : after.size().expandedTo( before.size() );
	return QRectF( origin, QSizeF( size.width() * zoom, size.height() * zoom ) );
}

void CompareView::paintEvent( QPaintEvent * ) {
	QPainter painter( this );
	painter.fillRect( rect(), QColor( 32, 32, 32 ) );
	const QRectF target = Target();
	if ( before.isNull() && after.isNull() ) {
		painter.setPen( QColor( 160, 160, 160 ) );
		painter.drawText( rect(), Qt::AlignCenter, tr( "no picture" ) );
		return;
	}
	// a checker under the picture shows through its alpha
	const QRect visible = target.toAlignedRect().intersected( rect() );
	painter.save();
	painter.setClipRect( visible );
	const int cell = 12;
	for ( int y = visible.top() - visible.top() % cell; y <= visible.bottom(); y += cell ) {
		for ( int x = visible.left() - visible.left() % cell; x <= visible.right(); x += cell ) {
			const bool dark = ( ( x / cell + y / cell ) & 1 ) != 0;
			painter.fillRect( x, y, cell, cell, dark ? QColor( 70, 70, 70 ) : QColor( 96, 96, 96 ) );
		}
	}
	painter.restore();

	const bool both = !before.isNull() && !after.isNull();
	const double splitX = both ? split * width() : width();
	const auto draw = [&]( const QImage & image, const QRectF & clip ) {
		if ( image.isNull() || clip.isEmpty() ) {
			return;
		}
		painter.save();
		painter.setClipRect( clip );
		// smooth while a picture pixel is small, squares once it is large enough to count
		const double pixel = target.width() / image.width();
		painter.setRenderHint( QPainter::SmoothPixmapTransform, pixel < NEAREST_ZOOM );
		painter.drawImage( target, image );
		painter.restore();
	};
	draw( before.isNull() ? after : before, QRectF( 0, 0, splitX, height() ) );
	if ( both ) {
		draw( after, QRectF( splitX, 0, width() - splitX, height() ) );
		painter.setPen( QPen( QColor( 255, 255, 255 ), 1 ) );
		painter.drawLine( QPointF( splitX, 0 ), QPointF( splitX, height() ) );
		painter.setPen( QColor( 255, 255, 255 ) );
		const QRectF left( 6, 4, splitX - 12, 20 );
		const QRectF right( splitX + 6, 4, width() - splitX - 12, 20 );
		painter.drawText( left, Qt::AlignLeft | Qt::AlignTop, tr( "before" ) );
		painter.drawText( right, Qt::AlignRight | Qt::AlignTop, tr( "after" ) );
	}
}

void CompareView::mousePressEvent( QMouseEvent * event ) {
	lastMouse = event->position();
	if ( event->button() == Qt::LeftButton ) {
		split = qBound( 0.0, event->position().x() / qMax( 1, width() ), 1.0 );
		update();
	}
}

void CompareView::mouseMoveEvent( QMouseEvent * event ) {
	if ( event->buttons() & Qt::LeftButton ) {
		split = qBound( 0.0, event->position().x() / qMax( 1, width() ), 1.0 );
		update();
	} else if ( event->buttons() & ( Qt::RightButton | Qt::MiddleButton ) ) {
		origin += event->position() - lastMouse;
		fitted = false;
		update();
	}
	lastMouse = event->position();
}

void CompareView::mouseDoubleClickEvent( QMouseEvent * ) {
	Fit();
	update();
}

void CompareView::wheelEvent( QWheelEvent * event ) {
	const double factor = ( event->angleDelta().y() > 0 ) ? 1.25 : 0.8;
	const double next = qBound( MIN_ZOOM, zoom * factor, MAX_ZOOM );
	// the picture point under the cursor stays under it
	const QPointF cursor = event->position();
	origin = cursor - ( cursor - origin ) * ( next / zoom );
	zoom = next;
	fitted = false;
	update();
}

void CompareView::resizeEvent( QResizeEvent * ) {
	if ( fitted ) {
		Fit();
	}
}

CompareDialog::CompareDialog( QWidget * parent ) : QDialog( parent ) {
	setObjectName( QStringLiteral( "texGenCompare" ) );
	setWindowFlag( Qt::WindowMaximizeButtonHint, true );
	resize( 960, 720 );
	view = new CompareView( this );
	view->setObjectName( QStringLiteral( "texGenCompareView" ) );
	caption = new QLabel( this );
	caption->setObjectName( QStringLiteral( "texGenCompareCaption" ) );
	caption->setTextInteractionFlags( Qt::TextSelectableByMouse );
	auto * const layout = new QVBoxLayout( this );
	layout->setContentsMargins( 4, 4, 4, 4 );
	layout->addWidget( view, 1 );
	layout->addWidget( caption );
}

void CompareDialog::Show( const QString & title, const QImage & before, const QImage & after, const QString & beforeText, const QString & afterText ) {
	setWindowTitle( title );
	view->SetImages( before, after );
	caption->setText( after.isNull() ? beforeText : tr( "before: %1    after: %2" ).arg( beforeText, afterText ) );
	show();
	raise();
	activateWindow();
}

} // namespace texgenui
