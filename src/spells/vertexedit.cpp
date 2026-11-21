#include "spellbook.h"

#include "gl/gltools.h"
#include "model/nifproxymodel.h"
#include "nifskope.h"
#include "ui/widgets/nifview.h"

#include <QAbstractItemModel>
#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QLabel>
#include <QSpinBox>
#include <QVBoxLayout>


// Brief description is deliberately not autolinked to class Spell
/*! \file vertexedit.cpp
 * \brief Editing every vertex that is selected at once.
 *
 * NifSkope already lets you select more than one row in the details tree: the tree is created
 * with QAbstractItemView::ExtendedSelection (nifskope.cpp), and it binds the NifModel directly
 * rather than the block-list proxy, so the selected indexes are model indexes and need no
 * mapping. `SelVertex` is only a *draw* mode, though - it renders points and highlights the one
 * vertex under the current index - so until now there was nothing that acted on a multi-row
 * selection of vertices. These spells are that action.
 *
 * Three layouts are in the wild and all three are resolved here:
 *
 *   NiGeometryData   `Vertices` array, with a sibling `Vertex Colors` array indexed the same way
 *   BSGeometry       `Vertices` + `Vertex Colors` arrays on the same block
 *   BSTriShape (SSE) `Vertex Data` array of BSVertexDataSSE records, each carrying its own
 *                    `Vertex` and `Vertex Colors`
 *
 * The selection may be made on the position rows or on the colour rows; either resolves to the
 * same vertex, so a user who has the `Vertex Colors` column open does not have to switch.
 */

namespace
{

//! The two model items that make up one vertex, either of which may be absent.
struct VertexRef
{
	QPersistentModelIndex position;
	QPersistentModelIndex color;
};

//! A vertex array as it is laid out on one block.
struct VertexLayout
{
	bool valid = false;
	//! Either a `Vertices` array of positions, or a `Vertex Data` array of per-vertex records.
	QModelIndex positions;
	bool perVertexRecords = false;
	QModelIndex colors; //!< Sibling colour array, when the layout keeps colours separately
};

/*! Work out how one block stores its vertices.
 *
 * Returns an invalid layout rather than guessing, so a block this does not understand is
 * simply not acted on instead of being edited in the wrong place.
 */
VertexLayout layoutForBlock( const NifModel * nif, const QModelIndex & block )
{
	VertexLayout out;
	if ( !( nif && block.isValid() ) )
		return out;

	if ( QModelIndex v = nif->getIndex( block, "Vertices" ); v.isValid() && nif->isArray( v ) ) {
		out.positions = v;
		out.perVertexRecords = false;
		out.valid = true;
	} else if ( QModelIndex vd = nif->getIndex( block, "Vertex Data" ); vd.isValid() && nif->isArray( vd ) ) {
		out.positions = vd;
		out.perVertexRecords = true;
		out.valid = true;
	} else {
		return out;
	}

	if ( !out.perVertexRecords ) {
		if ( QModelIndex c = nif->getIndex( block, "Vertex Colors" ); c.isValid() && nif->isArray( c ) )
			out.colors = c;
	}

	return out;
}

/*! Translate an index from any view into this NifModel's own index space.
 *
 * The Block List is bound to a NifProxyModel, so a block picked there is a proxy index. Passing
 * that straight to NifModel would address the wrong row, so it is mapped first. Anything that
 * belongs to neither the model nor its proxy is reported invalid rather than guessed at.
 */
QModelIndex nifIndexOf( const NifModel * nif, const QModelIndex & index )
{
	if ( !( nif && index.isValid() ) )
		return QModelIndex();
	if ( index.model() == nif )
		return index;
	if ( auto proxy = qobject_cast<const NifProxyModel *>( index.model() ) )
		return proxy->mapTo( index );
	return QModelIndex();
}

//! Resolve one selected model index to the vertex it belongs to.
bool resolveVertex( const NifModel * nif, const QModelIndex & indexIn, VertexRef & ref )
{
	const QModelIndex index = nifIndexOf( nif, indexIn );
	if ( !index.isValid() )
		return false;

	const QModelIndex parent = index.parent();
	if ( !parent.isValid() )
		return false;

	const QModelIndex block = parent.parent();
	if ( !block.isValid() )
		return false;

	VertexLayout layout = layoutForBlock( nif, block );
	if ( !layout.valid )
		return false;

	// The selection is on a position row (or a per-vertex record).
	if ( parent == layout.positions ) {
		const int row = index.row();
		if ( row < 0 || row >= nif->rowCount( layout.positions ) )
			return false;
		const QModelIndex rowIndex = nif->getIndex( layout.positions, row );
		if ( !rowIndex.isValid() )
			return false;

		if ( layout.perVertexRecords ) {
			ref.position = nif->getIndex( rowIndex, "Vertex" );
			ref.color = nif->getIndex( rowIndex, "Vertex Colors" );
		} else {
			ref.position = rowIndex;
			if ( layout.colors.isValid() && row < nif->rowCount( layout.colors ) )
				ref.color = nif->getIndex( layout.colors, row );
		}
		return ref.position.isValid() || ref.color.isValid();
	}

	// The selection is on a colour row.
	if ( layout.colors.isValid() && parent == layout.colors ) {
		const int row = index.row();
		if ( row < 0 || row >= nif->rowCount( layout.colors ) )
			return false;
		ref.color = nif->getIndex( layout.colors, row );
		if ( layout.positions.isValid() && row < nif->rowCount( layout.positions ) )
			ref.position = nif->getIndex( layout.positions, row );
		return ref.position.isValid() || ref.color.isValid();
	}

	return false;
}

/*! The block a selection stands for when it names the WHOLE shape.
 *
 * Picking a shape in the Block List, or its `Vertices` / `Vertex Data` array row in the details
 * tree, means "every vertex of this shape" -- which is the common case when the whole surface
 * needs one colour or one offset, and it saves expanding several hundred rows by hand.
 */
QModelIndex shapeBlockOf( const NifModel * nif, const QModelIndex & indexIn )
{
	const QModelIndex index = nifIndexOf( nif, indexIn );
	if ( !index.isValid() )
		return QModelIndex();

	// The block row itself (this is what the Block List gives you).
	if ( layoutForBlock( nif, index ).valid )
		return index;

	// The array row that holds the vertices.
	const QModelIndex parent = index.parent();
	if ( parent.isValid() ) {
		VertexLayout layout = layoutForBlock( nif, parent );
		if ( layout.valid && ( index == layout.positions || index == layout.colors ) )
			return parent;
	}

	return QModelIndex();
}

//! Append every vertex of one block. False when the block holds no vertices this tool understands.
bool appendAllVertices( const NifModel * nif, const QModelIndex & block, QVector<VertexRef> & out )
{
	VertexLayout layout = layoutForBlock( nif, block );
	if ( !layout.valid )
		return false;

	const int rows = nif->rowCount( layout.positions );
	bool any = false;
	for ( int r = 0; r < rows; r++ ) {
		const QModelIndex rowIndex = nif->getIndex( layout.positions, r );
		if ( !rowIndex.isValid() )
			continue;

		VertexRef ref;
		if ( layout.perVertexRecords ) {
			ref.position = nif->getIndex( rowIndex, "Vertex" );
			ref.color = nif->getIndex( rowIndex, "Vertex Colors" );
		} else {
			ref.position = rowIndex;
			if ( layout.colors.isValid() && r < nif->rowCount( layout.colors ) )
				ref.color = nif->getIndex( layout.colors, r );
		}

		if ( ref.position.isValid() || ref.color.isValid() ) {
			out.append( ref );
			any = true;
		}
	}
	return any;
}

/*! Every vertex the user has selected, in model order, without duplicates.
 *
 * Falls back to the index the spell was invoked on when the tree has no multi-selection, so a
 * plain right-click on one vertex still works.
 */
QVector<VertexRef> collectSelection( const NifModel * nif, const QModelIndex & fallback )
{
	QVector<VertexRef> out;
	QVector<QModelIndex> selected;

	// NifSkope keeps its details tree private, so find the NifTreeView that is bound to *this*
	// model. There are three tree views in the window (block list, details, header) and the
	// block list is bound to the proxy, so the model identity is the reliable discriminator.
	if ( auto w = dynamic_cast<NifSkope *>( const_cast<NifModel *>( nif )->getWindow() ); w ) {
		for ( NifTreeView * view : w->findChildren<NifTreeView *>() ) {
			if ( view->model() != nif )
				continue;
			if ( QItemSelectionModel * sel = view->selectionModel() ) {
				const QModelIndexList list = sel->selectedIndexes();
				for ( const QModelIndex & i : list ) {
					if ( i.column() == NifModel::ValueCol || i.column() == NifModel::NameCol )
						selected.append( i );
				}
			}
			if ( !selected.isEmpty() )
				break;
		}
	}

	if ( selected.isEmpty() && fallback.isValid() )
		selected.append( fallback );

	for ( const QModelIndex & i : selected ) {
		VertexRef ref;
		if ( !resolveVertex( nif, i, ref ) )
			continue;
		bool seen = false;
		for ( const VertexRef & e : out ) {
			if ( e.position == ref.position && e.color == ref.color ) {
				seen = true;
				break;
			}
		}
		if ( !seen )
			out.append( ref );
	}

	// Nothing resolved to an individual vertex, so the selection may name whole shapes.
	if ( out.isEmpty() ) {
		for ( const QModelIndex & i : selected ) {
			const QModelIndex block = shapeBlockOf( nif, i );
			if ( block.isValid() )
				appendAllVertices( nif, block, out );
		}
	}

	return out;
}

//! Read a position as a Vector3, or report that this vertex type is not understood.
bool readPosition( const NifModel * nif, const QModelIndex & index, Vector3 & v )
{
	if ( !index.isValid() )
		return false;
	if ( nif->getValue( index ).type() == NifValue::tVector3 ) {
		v = nif->get<Vector3>( index );
		return true;
	}
	return false;
}

bool writePosition( NifModel * nif, const QModelIndex & index, const Vector3 & v )
{
	if ( !index.isValid() || nif->getValue( index ).type() != NifValue::tVector3 )
		return false;
	nif->set<Vector3>( index, v );
	return true;
}

//! Read a colour scaled to 0..255, whichever of the two colour types the block uses.
bool readColor( const NifModel * nif, const QModelIndex & index, int & r, int & g, int & b, int & a )
{
	if ( !index.isValid() )
		return false;
	const auto type = nif->getValue( index ).type();
	if ( type == NifValue::tByteColor4 ) {
		ByteColor4 c = nif->get<ByteColor4>( index );
		r = int( c.red() );
		g = int( c.green() );
		b = int( c.blue() );
		a = int( c.alpha() );
		return true;
	}
	if ( type == NifValue::tColor4 ) {
		Color4 c = nif->get<Color4>( index );
		r = qBound( 0, int( c.red() * 255.0f + 0.5f ), 255 );
		g = qBound( 0, int( c.green() * 255.0f + 0.5f ), 255 );
		b = qBound( 0, int( c.blue() * 255.0f + 0.5f ), 255 );
		a = qBound( 0, int( c.alpha() * 255.0f + 0.5f ), 255 );
		return true;
	}
	return false;
}

bool writeColor( NifModel * nif, const QModelIndex & index, int r, int g, int b, int a )
{
	if ( !index.isValid() )
		return false;
	const auto type = nif->getValue( index ).type();
	if ( type == NifValue::tByteColor4 ) {
		// ByteColor4 derives from Color4, so it is constructed from a float vector and packs
		// itself; there is no four-byte constructor.
		nif->set<ByteColor4>( index, ByteColor4( FloatVector4( float( r ) / 255.0f, float( g ) / 255.0f,
															  float( b ) / 255.0f, float( a ) / 255.0f ) ) );
		return true;
	}
	if ( type == NifValue::tColor4 ) {
		nif->set<Color4>( index, Color4( float( r ) / 255.0f, float( g ) / 255.0f, float( b ) / 255.0f,
										float( a ) / 255.0f ) );
		return true;
	}
	return false;
}

//! Where a spell of this family is offered.
bool indexLooksLikeAVertex( const NifModel * nif, const QModelIndex & index )
{
	VertexRef ref;
	if ( resolveVertex( nif, index, ref ) )
		return true;
	return shapeBlockOf( nif, index ).isValid();
}

//! Three spin boxes for an X/Y/Z option.
QWidget * makeVectorRow( QDoubleSpinBox *& x, QDoubleSpinBox *& y, QDoubleSpinBox *& z, double lo, double hi )
{
	auto * w = new QWidget();
	auto * l = new QHBoxLayout( w );
	auto mk = [&]( QDoubleSpinBox *& box ) {
		box = new QDoubleSpinBox();
		box->setRange( lo, hi );
		box->setDecimals( 4 );
		box->setSingleStep( 1.0 );
		box->setMinimumWidth( 96 );
		l->addWidget( box );
	};
	mk( x );
	mk( y );
	mk( z );
	l->setContentsMargins( 0, 0, 0, 0 );
	return w;
}

void reportOutcome( int changed, int skipped )
{
	QString msg = Spell::tr( "%1 vertex(es) changed" ).arg( changed );
	if ( skipped > 0 )
		msg += Spell::tr( ", %1 skipped (that block stores its vertices in a form this tool does not edit)" )
				   .arg( skipped );
	// The result is reported on the status bar by the caller's window; a modal box here would
	// interrupt a sequence of edits.
	qDebug().noquote() << msg;
}

} // namespace


//! Set the colour and alpha of every selected vertex
class spSetSelectedVertexColor final : public Spell
{
public:
	QString name() const override final { return Spell::tr( "Set Color of Selected..." ); }
	QString page() const override final { return Spell::tr( "Vertex" ); }

	bool isApplicable( const NifModel * nif, const QModelIndex & index ) override final
	{
		return indexLooksLikeAVertex( nif, index );
	}

	QModelIndex cast( NifModel * nif, const QModelIndex & index ) override final
	{
		const QVector<VertexRef> verts = collectSelection( nif, index );
		if ( verts.isEmpty() )
			return index;

		// Seed the dialog from the first selected vertex so a small change is a small edit.
		int r = 255, g = 255, b = 255, a = 255;
		for ( const VertexRef & v : verts ) {
			if ( readColor( nif, v.color, r, g, b, a ) )
				break;
		}

		QDialog dlg( qApp->activeWindow() );
		dlg.setWindowTitle( Spell::tr( "Set Color of %1 Selected Vertex(es)" ).arg( verts.size() ) );
		auto * top = new QVBoxLayout( &dlg );

		auto * box = new QGroupBox( Spell::tr( "Vertex color (RGBA)" ), &dlg );
		auto * form = new QFormLayout( box );
		auto mkSpin = [&]( const QString & label, int value ) {
			auto * s = new QSpinBox();
			s->setRange( 0, 255 );
			s->setValue( value );
			form->addRow( label, s );
			return s;
		};
		auto * sr = mkSpin( Spell::tr( "Red" ), r );
		auto * sg = mkSpin( Spell::tr( "Green" ), g );
		auto * sb = mkSpin( Spell::tr( "Blue" ), b );
		auto * sa = mkSpin( Spell::tr( "Alpha" ), a );
		top->addWidget( box );

		auto * hint = new QLabel( Spell::tr( "Vertex color is multiplied by the texture's alpha, "
											"so alpha 255 leaves the texture in charge." ) );
		hint->setWordWrap( true );
		top->addWidget( hint );

		auto * buttons = new QDialogButtonBox( QDialogButtonBox::Ok | QDialogButtonBox::Cancel );
		QObject::connect( buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept );
		QObject::connect( buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject );
		top->addWidget( buttons );

		if ( dlg.exec() != QDialog::Accepted )
			return index;

		const int nr = sr->value();
		const int ng = sg->value();
		const int nb = sb->value();
		const int na = sa->value();

		int changed = 0;
		int skipped = 0;
		nif->setState( BaseModel::Processing );
		for ( const VertexRef & v : verts ) {
			if ( writeColor( nif, v.color, nr, ng, nb, na ) )
				changed++;
			else
				skipped++;
		}
		nif->restoreState();

		reportOutcome( changed, skipped );
		return index;
	}
};

REGISTER_SPELL( spSetSelectedVertexColor )


//! Add an offset to every selected vertex
class spOffsetSelectedVertices final : public Spell
{
public:
	QString name() const override final { return Spell::tr( "Offset Selected Vertices..." ); }
	QString page() const override final { return Spell::tr( "Vertex" ); }

	bool isApplicable( const NifModel * nif, const QModelIndex & index ) override final
	{
		return indexLooksLikeAVertex( nif, index );
	}

	QModelIndex cast( NifModel * nif, const QModelIndex & index ) override final
	{
		const QVector<VertexRef> verts = collectSelection( nif, index );
		if ( verts.isEmpty() )
			return index;

		QDialog dlg( qApp->activeWindow() );
		dlg.setWindowTitle( Spell::tr( "Offset %1 Selected Vertex(es)" ).arg( verts.size() ) );
		auto * top = new QVBoxLayout( &dlg );

		QDoubleSpinBox * dx = nullptr;
		QDoubleSpinBox * dy = nullptr;
		QDoubleSpinBox * dz = nullptr;
		auto * box = new QGroupBox( Spell::tr( "Add to each vertex (model units)" ), &dlg );
		auto * form = new QFormLayout( box );
		form->addRow( Spell::tr( "X / Y / Z" ), makeVectorRow( dx, dy, dz, -100000.0, 100000.0 ) );
		top->addWidget( box );
		auto * hint = new QLabel( Spell::tr( "Every selected vertex moves by the same amount, so their "
											"shape relative to each other is preserved." ) );
		hint->setWordWrap( true );
		top->addWidget( hint );

		auto * buttons = new QDialogButtonBox( QDialogButtonBox::Ok | QDialogButtonBox::Cancel );
		QObject::connect( buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept );
		QObject::connect( buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject );
		top->addWidget( buttons );

		if ( dlg.exec() != QDialog::Accepted )
			return index;

		const float ox = float( dx->value() );
		const float oy = float( dy->value() );
		const float oz = float( dz->value() );

		int changed = 0;
		int skipped = 0;
		nif->setState( BaseModel::Processing );
		for ( const VertexRef & v : verts ) {
			Vector3 p;
			if ( !readPosition( nif, v.position, p ) ) {
				skipped++;
				continue;
			}
			p[0] += ox;
			p[1] += oy;
			p[2] += oz;
			if ( writePosition( nif, v.position, p ) )
				changed++;
			else
				skipped++;
		}
		nif->restoreState();

		reportOutcome( changed, skipped );
		return index;
	}
};

REGISTER_SPELL( spOffsetSelectedVertices )


//! Move every selected vertex to one point
class spMoveSelectedVerticesTo final : public Spell
{
public:
	QString name() const override final { return Spell::tr( "Move Selected To Point..." ); }
	QString page() const override final { return Spell::tr( "Vertex" ); }

	bool isApplicable( const NifModel * nif, const QModelIndex & index ) override final
	{
		return indexLooksLikeAVertex( nif, index );
	}

	QModelIndex cast( NifModel * nif, const QModelIndex & index ) override final
	{
		const QVector<VertexRef> verts = collectSelection( nif, index );
		if ( verts.isEmpty() )
			return index;

		// Seed from the centroid, which is the least surprising starting value.
		Vector3 sum( 0.0f, 0.0f, 0.0f );
		int n = 0;
		for ( const VertexRef & v : verts ) {
			Vector3 p;
			if ( readPosition( nif, v.position, p ) ) {
				sum[0] += p[0];
				sum[1] += p[1];
				sum[2] += p[2];
				n++;
			}
		}
		if ( n > 0 ) {
			sum[0] /= float( n );
			sum[1] /= float( n );
			sum[2] /= float( n );
		}

		QDialog dlg( qApp->activeWindow() );
		dlg.setWindowTitle( Spell::tr( "Move %1 Selected Vertex(es) To" ).arg( verts.size() ) );
		auto * top = new QVBoxLayout( &dlg );

		auto * box = new QGroupBox( Spell::tr( "Target point (model units)" ), &dlg );
		auto * form = new QFormLayout( box );
		QDoubleSpinBox * tx = nullptr;
		QDoubleSpinBox * ty = nullptr;
		QDoubleSpinBox * tz = nullptr;
		form->addRow( Spell::tr( "X / Y / Z" ), makeVectorRow( tx, ty, tz, -100000.0, 100000.0 ) );
		tx->setValue( double( sum[0] ) );
		ty->setValue( double( sum[1] ) );
		tz->setValue( double( sum[2] ) );
		top->addWidget( box );

		auto * hint = new QLabel( Spell::tr( "All selected vertices collapse onto this single point. "
											"To shift them together without collapsing them, use "
											"Offset Selected Vertices instead." ) );
		hint->setWordWrap( true );
		top->addWidget( hint );

		auto * buttons = new QDialogButtonBox( QDialogButtonBox::Ok | QDialogButtonBox::Cancel );
		QObject::connect( buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept );
		QObject::connect( buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject );
		top->addWidget( buttons );

		if ( dlg.exec() != QDialog::Accepted )
			return index;

		Vector3 target( float( tx->value() ), float( ty->value() ), float( tz->value() ) );

		int changed = 0;
		int skipped = 0;
		nif->setState( BaseModel::Processing );
		for ( const VertexRef & v : verts ) {
			if ( writePosition( nif, v.position, target ) )
				changed++;
			else
				skipped++;
		}
		nif->restoreState();

		reportOutcome( changed, skipped );
		return index;
	}
};

REGISTER_SPELL( spMoveSelectedVerticesTo )
