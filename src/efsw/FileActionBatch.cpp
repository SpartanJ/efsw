#include <algorithm>
#include <cstring>
#include <deque>
#include <efsw/FileActionBatch.hpp>
#include <efsw/FileSystem.hpp>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>

#if !defined( S_IFMT ) && defined( _S_IFMT )
#define S_IFMT _S_IFMT
#endif
#if !defined( S_IFDIR ) && defined( _S_IFDIR )
#define S_IFDIR _S_IFDIR
#endif

namespace efsw {

// Required before C++17, where Moves::None is odr-used by assign().
constexpr size_t FileActionBatch::Moves::None;

FileActionBatch::Event::Event( WatchID watchid, const std::string& directory,
							   const std::string& filename, Action action,
							   const std::string& oldFilename, const FileInfo& fileInfo,
							   FileWatchListener* listener, Watcher* owner ) :
	Watch( watchid ),
	Directory( directory ),
	Filename( filename ),
	ActionType( action ),
	ArrivalChange( false ),
	Released( false ),
	Untracked( false ),
	OldFilename( oldFilename ),
	Info( fileInfo ),
	Listener( listener ),
	Owner( owner ) {}

void FileActionBatch::clear() {
	mEvents.clear();
}

void FileActionBatch::releaseScratch( size_t events ) {
	mLargestPass = std::max( mLargestPass, events );
	if ( mLargestPass <= RetainedEvents || 4 * events >= mLargestPass )
		return;
	mScratch = Scratch();
	mMoves = Moves();
	std::vector<Event>().swap( mEvents );
	mLargestPass = events;
}

void FileActionBatch::markUntracked() {
	if ( !mEvents.empty() )
		mEvents.back().Untracked = true;
}

void FileActionBatch::add( WatchID watchid, const std::string& directory,
						   const std::string& filename, Action action,
						   const std::string& oldFilename, const FileInfo& fileInfo,
						   FileWatchListener* listener, Watcher* owner ) {
	mEvents.emplace_back( watchid, directory, filename, action, oldFilename, fileInfo, listener,
						  owner );
}

/// The length of a directory path without its final separator.
static size_t directoryLength( const std::string& directory ) {
	return !directory.empty() && directory.back() == FileSystem::getOSSlash() ? directory.size() - 1
																			  : directory.size();
}

/// Whether two paths are the same, with or without a final separator. On Windows either
/// separator is one: a registration's own path, as given, can have the other.
static bool samePath( const std::string& a, const std::string& b ) {
	const size_t length = directoryLength( a );
	if ( length != directoryLength( b ) )
		return false;
#if EFSW_OS == EFSW_OS_WIN
	for ( size_t i = 0; i < length; i++ )
		if ( a[i] != b[i] &&
			 !( ( a[i] == '/' || a[i] == '\\' ) && ( b[i] == '/' || b[i] == '\\' ) ) )
			return false;
	return true;
#else
	return 0 == a.compare( 0, length, b, 0, length );
#endif
}

/// Whether the registration's own scans report the path: below its directory, and directly in
/// it unless it is recursive. Compared with either separator on Windows.
static bool covers( const Watcher* owner, const std::string& path ) {
	if ( NULL == owner || owner->Directory.empty() )
		return false;
	const size_t length = directoryLength( owner->Directory );
	if ( path.size() <= length + 1 )
		return false;
	auto slash = []( char c ) {
#if EFSW_OS == EFSW_OS_WIN
		return c == '/' || c == '\\';
#else
		return c == FileSystem::getOSSlash();
#endif
	};
	for ( size_t i = 0; i < length; i++ ) {
		const char a = owner->Directory[i];
		const char b = path[i];
		if ( a != b && !( slash( a ) && slash( b ) ) )
			return false;
	}
	if ( !slash( path[length] ) )
		return false;
	if ( owner->Recursive )
		return true;
	for ( size_t i = length + 1; i < path.size(); i++ )
		if ( slash( path[i] ) && i + 1 < path.size() )
			return false;
	return true;
}

/// @return The value of the directory among roots, by path without a final separator, that
/// contains the path, not the path itself even when it ends with a separator; or none.
template <typename Value>
static Value enclosingRoot( const std::unordered_map<std::string, Value>& roots,
							const std::string& path, Value none ) {
	const size_t length = directoryLength( path );
	if ( roots.empty() || 0 == length )
		return none;
	for ( size_t slash = path.rfind( FileSystem::getOSSlash(), length - 1 );
		  slash != std::string::npos && slash > 0;
		  slash = path.rfind( FileSystem::getOSSlash(), slash - 1 ) ) {
		auto root = roots.find( path.substr( 0, slash ) );
		if ( root != roots.end() )
			return root->second;
	}
	return none;
}

/// The value of the deepest directory of a map that contains a path, by paths without a final
/// separator. Each directory is looked up once: the paths below it share its lookup.
template <typename Value> class NearestDirectory {
  public:
	NearestDirectory( const std::unordered_map<std::string, Value>& directories, Value none ) :
		mDirectories( directories ), mNone( none ) {}

	/// @return The value of the deepest directory of the map that contains the path, not the
	/// path itself, or none.
	Value of( const std::string& path ) {
		const size_t length = directoryLength( path );
		if ( 0 == length )
			return mNone;
		const size_t slash = path.rfind( FileSystem::getOSSlash(), length - 1 );
		if ( std::string::npos == slash || 0 == slash )
			return mNone;
		// The directories from the path's own up to the first one known.
		std::vector<std::string> unknown;
		Value found = mNone;
		for ( std::string directory = path.substr( 0, slash ); !directory.empty(); ) {
			auto known = mKnown.find( directory );
			if ( known != mKnown.end() ) {
				found = known->second;
				break;
			}
			auto listed = mDirectories.find( directory );
			if ( listed != mDirectories.end() ) {
				found = listed->second;
				mKnown[directory] = found;
				break;
			}
			unknown.push_back( directory );
			const size_t parent = directory.rfind( FileSystem::getOSSlash() );
			if ( std::string::npos == parent || 0 == parent )
				break;
			directory.resize( parent );
		}
		for ( const std::string& directory : unknown )
			mKnown[directory] = found;
		return found;
	}

  private:
	const std::unordered_map<std::string, Value>& mDirectories;
	Value mNone;
	std::unordered_map<std::string, Value> mKnown;
};

static bool metadataMatches( const FileInfo& source, const FileInfo& destination ) {
	if ( source.isDirectory() != destination.isDirectory() ||
		 source.isRegularFile() != destination.isRegularFile() ||
		 source.OwnerId != destination.OwnerId || source.GroupId != destination.GroupId ||
		 source.Permissions != destination.Permissions )
		return false;
	// A directory's size and modification time change whenever its entries change, and
	// moving it to another parent rewrites its ".." entry on some filesystems. Directories
	// cannot be hard-linked, so the device and inode identity alone is unambiguous.
	if ( source.isDirectory() )
		return true;
	return source.ModificationTime == destination.ModificationTime &&
		   source.Size == destination.Size;
}

void FileActionBatch::beginPass() {
	resetSourceIndex();
	mSegments.clear();
	mHeld.erase( std::remove_if( mHeld.begin(), mHeld.end(),
								 []( const Event& event ) { return event.Canceled; } ),
				 mHeld.end() );
	for ( Event& event : mHeld )
		event.Released = true;
	mEvents.insert( mEvents.begin(), std::make_move_iterator( mHeld.begin() ),
					std::make_move_iterator( mHeld.end() ) );
	mHeld.clear();
	mReleased = mEvents.size();
	mPassReleased = mReleased;
}

void FileActionBatch::addSegment( Watcher* owner, size_t begin ) {
	for ( size_t i = begin; i < mEvents.size(); i++ )
		if ( NULL == mEvents[i].Owner )
			mEvents[i].Owner = owner;
	mSegments.push_back( { owner, begin, mEvents.size() } );
}

void FileActionBatch::scanned( Watcher* watcher ) {
	if ( !watcher->collectsSharedActions() )
		return;
	addSegment( watcher, mSegments.empty() ? mReleased : mSegments.back().End );
}

void FileActionBatch::cancel() {
	for ( Event& event : mEvents )
		event.Canceled = true;
}

void FileActionBatch::forget( Watcher* watcher ) {
	// A dispatch may be iterating mEvents, and the changes of a moved tree point into mHeld:
	// flag the events instead of erasing them. The next pass drops the held ones.
	for ( Event& event : mHeld ) {
		if ( event.Owner == watcher )
			event.Canceled = true;
	}
	for ( Event& event : mEvents ) {
		if ( event.Owner == watcher )
			event.Canceled = true;
	}
	for ( Segment& segment : mSegments ) {
		if ( segment.Owner == watcher )
			segment.Owner = NULL;
	}
}

void FileActionBatch::addSourceTree( const FileInfo& directory, std::vector<FileInfoList> lists ) {
	if ( directory.Inode == 0 )
		return;
	resetSourceIndex();
	auto tree = mSourceTrees.find( directory.identity() );
	if ( tree == mSourceTrees.end() ) {
		mSourceTrees.emplace( directory.identity(), std::move( lists ) );
		return;
	}
	// Given up again where it went: a move from where it was first given up is compared with
	// the tree it left there. Only what was listed at this place is replaced.
	const size_t length = directoryLength( directory.Filepath );
	for ( FileInfoList& list : tree->second )
		list.erase( std::remove_if( list.begin(), list.end(),
									[&]( const FileInfo& entry ) {
										return entry.Filepath.size() > length + 1 &&
											   entry.Filepath[length] ==
												   FileSystem::getOSSlash() &&
											   0 == entry.Filepath.compare(
														0, length, directory.Filepath, 0,
														length );
									} ),
					list.end() );
	for ( FileInfoList& list : lists )
		tree->second.push_back( std::move( list ) );
}

void FileActionBatch::pruneSourceTrees() {
	resetSourceIndex();
	if ( mSourceTrees.empty() )
		return;
	std::unordered_map<FileIdentity, std::vector<FileInfoList>, FileIdentityHash> kept;
	for ( const Event& event : mHeld ) {
		if ( event.ActionType != Actions::Delete || event.Canceled )
			continue;
		auto tree = mSourceTrees.find( event.Info.identity() );
		if ( tree != mSourceTrees.end() )
			kept.emplace( tree->first, std::move( tree->second ) );
	}
	mSourceTrees.swap( kept );
}

std::unordered_map<std::string, FileIdentity> FileActionBatch::evidenceRoots() const {
	std::unordered_map<std::string, FileIdentity> roots;
	if ( mSourceTrees.empty() )
		return roots;
	auto add = [&]( const Event& event ) {
		if ( Actions::Delete == event.ActionType && event.Info.Inode != 0 &&
			 mSourceTrees.count( event.Info.identity() ) )
			roots[event.Info.Filepath.substr( 0, directoryLength( event.Info.Filepath ) )] =
				event.Info.identity();
	};
	for ( const Event& event : mEvents )
		add( event );
	// A deleted directory held to the next pass still left its tree in this one: a directory
	// moved out of it before is compared with it.
	for ( const Event& event : mHeld )
		if ( !event.Canceled )
			add( event );
	return roots;
}

void FileActionBatch::addHalves( size_t begin ) {
	IdentityTable<Halves>& halves = mScratch.HalvesSeen;
	if ( 0 == begin )
		halves.clear();
	for ( size_t i = begin; i < mEvents.size(); i++ ) {
		const Event& event = mEvents[i];
		if ( event.Info.Inode == 0 )
			continue;
		if ( event.ActionType == Actions::Add )
			halves[event.Info.identity()].Added = true;
		else if ( event.ActionType == Actions::Delete )
			halves[event.Info.identity()].Deleted = true;
	}
}

const FileActionBatch::Halves& FileActionBatch::halvesOf( const FileIdentity& identity ) const {
	static const Halves none;
	const Halves* halves = mScratch.HalvesSeen.find( identity );
	return halves ? *halves : none;
}

void FileActionBatch::rescanMoveSources() {
	const size_t count = mSegments.size();
	std::vector<bool>& rescanned = mScratch.Rescanned;
	rescanned.assign( count, false );
	// Identities of the unpaired Adds collected after the segment being considered, sorted.
	std::vector<FileIdentity>& later = mScratch.Later;
	later.clear();
	for ( size_t s = count; s-- > 0; ) {
		later.erase( std::remove_if( later.begin(), later.end(),
									 [this]( const FileIdentity& identity ) {
										 return halvesOf( identity ).paired();
									 } ),
					 later.end() );
		// Copied, a rescan adds a segment.
		const Segment segment = mSegments[s];
		if ( segment.Owner && !later.empty() && segment.Owner->snapshotHasAny( later ) ) {
			size_t begin = mEvents.size();
			segment.Owner->watch();
			addHalves( begin );
			addSegment( segment.Owner, begin );
			rescanned[s] = true;
		}
		const size_t known = later.size();
		for ( size_t i = segment.Begin; i < segment.End; i++ ) {
			const Event& event = mEvents[i];
			if ( event.ActionType != Actions::Add || event.Info.Inode == 0 )
				continue;
			if ( !halvesOf( event.Info.identity() ).paired() )
				later.push_back( event.Info.identity() );
		}
		if ( later.size() > known ) {
			std::sort( later.begin(), later.end() );
			later.erase( std::unique( later.begin(), later.end() ), later.end() );
		}
	}
}

bool FileActionBatch::rescanArrivingTrees( const Moves& moves ) {
	if ( moves.Reconciled.empty() )
		return false;
	// Reuse the matching scratch: no per-watch containers or retained event history. An Add
	// outside a compared tree may have left its destination's still-cached snapshot. Include
	// unpaired Adds: native kqueue sources give up snapshots, not a Delete for each child.
	std::vector<size_t>& compared = mScratch.Position;
	compared.assign( mEvents.size(), 0 );
	for ( size_t move : moves.Reconciled )
		compared[move] = 1;
	// Within is found while matching in destination order: a subtree going to an earlier path
	// may be matched before its enclosing move. Look up those compared sources by path too,
	// without allocating path prefixes or doing a tree-by-tree search.
	std::vector<const FileInfo*>& sources = mScratch.Contents;
	bool sourcesIndexed = false;
	auto nestedSource = [&]( size_t move ) {
		if ( moves.Reconciled.size() < 2 )
			return false;
		if ( !sourcesIndexed ) {
			sourcesIndexed = true;
			sources.clear();
			for ( size_t root : moves.Reconciled )
				sources.push_back( &mEvents[moves.SourceOf[root]].Info );
			std::sort( sources.begin(), sources.end(), []( const FileInfo* a, const FileInfo* b ) {
				return a->Filepath.compare( 0, directoryLength( a->Filepath ), b->Filepath, 0,
											directoryLength( b->Filepath ) ) < 0;
			} );
		}
		const std::string& path = mEvents[moves.SourceOf[move]].Info.Filepath;
		for ( size_t length = path.rfind( FileSystem::getOSSlash(), directoryLength( path ) - 1 );
			  length != std::string::npos && length > 0;
			  length = path.rfind( FileSystem::getOSSlash(), length - 1 ) ) {
			auto root = std::lower_bound(
				sources.begin(), sources.end(), length, [&]( const FileInfo* entry, size_t end ) {
					return entry->Filepath.compare( 0, directoryLength( entry->Filepath ), path, 0,
													end ) < 0;
				} );
			if ( root != sources.end() && directoryLength( ( *root )->Filepath ) == length &&
				 path.compare( 0, length, ( *root )->Filepath, 0, length ) == 0 )
				return true;
		}
		return false;
	};
	std::vector<FileIdentity>& leaving = mScratch.Later;
	leaving.clear();
	mScratch.MoveCandidates.forEach( [&]( const Candidates& candidate ) {
		if ( !candidate.Added )
			return;
		const size_t move = moves.MoveOf[candidate.Created];
		// Entries claimed by an arriving tree are not separate arrivals. A compared subtree
		// can still leave an enclosing moved tree, so its own Add must be checked too.
		if ( Moves::None != move &&
			 ( move != candidate.Created ||
			   ( compared[move] && moves.Within.find( move ) == moves.Within.end() &&
				 !nestedSource( move ) ) ) )
			return;
		leaving.push_back( mEvents[candidate.Created].Info.identity() );
	} );
	if ( leaving.empty() )
		return false;
	std::sort( leaving.begin(), leaving.end() );
	leaving.erase( std::unique( leaving.begin(), leaving.end() ), leaving.end() );
	std::vector<size_t>& destinations = mScratch.Order;
	destinations.assign( moves.Reconciled.begin(), moves.Reconciled.end() );
	auto ownerBefore = [&]( size_t a, size_t b ) {
		return std::less<Watcher*>()( mEvents[a].Owner, mEvents[b].Owner );
	};
	std::sort( destinations.begin(), destinations.end(), ownerBefore );
	bool any = false;
	std::vector<bool>& rescanned = mScratch.Rescanned;
	for ( size_t s = 0; s < rescanned.size(); s++ ) {
		const Segment segment = mSegments[s];
		if ( rescanned[s] || NULL == segment.Owner )
			continue;
		auto destination =
			std::lower_bound( destinations.begin(), destinations.end(), segment.Owner,
							  [&]( size_t move, Watcher* owner ) {
								  return std::less<Watcher*>()( mEvents[move].Owner, owner );
							  } );
		if ( destination == destinations.end() || mEvents[*destination].Owner != segment.Owner ||
			 !segment.Owner->snapshotHasAny( leaving ) )
			continue;
		const size_t begin = mEvents.size();
		segment.Owner->watch();
		addHalves( begin );
		addSegment( segment.Owner, begin );
		rescanned[s] = true;
		any = true;
	}
	return any;
}

bool FileActionBatch::holdMoveSources( const Moves& moves ) {
	const std::vector<bool>& rescanned = mScratch.Rescanned;
	// For each watch, the position of its first held event.
	std::unordered_map<Watcher*, size_t> holdFrom;
	// Whether a watch scanned before the segment was not scanned again since. When the
	// segment has a Delete, that watch may only see the destination on its next scan.
	bool canWait = false;
	for ( size_t s = 0; s < rescanned.size(); s++ ) {
		const Segment& segment = mSegments[s];
		for ( size_t i = segment.Begin; canWait && segment.Owner && i < segment.End; i++ ) {
			const Event& event = mEvents[i];
			if ( event.ActionType == Actions::Delete && event.Info.Inode != 0 &&
				 moves.MoveOf[i] == Moves::None && !halvesOf( event.Info.identity() ).paired() ) {
				holdFrom.emplace( segment.Owner, i );
				break;
			}
		}
		if ( !rescanned[s] )
			canWait = true;
	}
	if ( holdFrom.empty() )
		return false;
	// A watch held from inside a directory it reported deleted earlier in the pass is held from
	// that directory's Delete: delivered now, it would tell the listener the held entry is gone
	// before a move out of it, on the next pass, names it. An identity added twice and deleted
	// once is not a hold of its own: a directory that arrived twice has a Delete like that.
	std::unordered_map<std::string, std::vector<size_t>> deletedDirectories;
	for ( size_t i = mReleased; i < mEvents.size(); i++ )
		if ( Actions::Delete == mEvents[i].ActionType && mEvents[i].Info.isDirectory() &&
			 Moves::None == moves.MoveOf[i] )
			deletedDirectories[mEvents[i].Info.Filepath.substr(
								   0, directoryLength( mEvents[i].Info.Filepath ) )]
				.push_back( i );
	for ( auto& hold : holdFrom ) {
		const std::string& path = mEvents[hold.second].Info.Filepath;
		bool found = false;
		for ( size_t slash = path.find( FileSystem::getOSSlash(), 1 );
			  !found && slash != std::string::npos && slash + 1 < path.size();
			  slash = path.find( FileSystem::getOSSlash(), slash + 1 ) ) {
			auto directory = deletedDirectories.find( path.substr( 0, slash ) );
			if ( directory == deletedDirectories.end() )
				continue;
			for ( size_t position : directory->second )
				if ( position < hold.second && mEvents[position].Owner == hold.first ) {
					hold.second = position;
					found = true;
					break;
				}
		}
	}

	// Later events of a held watch are held too, including those of its rescan.
	auto inHeldRange = [&]( size_t i ) {
		auto hold = i < mReleased ? holdFrom.end() : holdFrom.find( mEvents[i].Owner );
		return hold != holdFrom.end() && i >= hold->second;
	};
	// A held move's source stays where it is for the listener until the next pass: the
	// directories of this pass that contain it, deleted or moved, are held with it. Otherwise a
	// deleted one's Delete would come first, and the move would name a source the listener was
	// told is gone; a moved one's tree would be compared without the move out of it, and report
	// the entry deleted. A move is held from its destination. Holding their watches can hold more
	// moves. Those directories whose own event was released from the previous pass are not held
	// again: a move out of one is not held either, it falls apart. Its source is delivered with
	// the directory, and its destination, held, is an Add on the next pass.
	std::unordered_map<std::string, size_t>& leftDirectories = mScratch.LeftDirectories;
	leftDirectories.clear();
	std::unordered_set<std::string>& stayingDirectories = mScratch.StayingDirectories;
	stayingDirectories.clear();
	for ( size_t i = 0; i < mEvents.size(); i++ ) {
		const Event& event = mEvents[i];
		const size_t move = moves.MoveOf[i];
		if ( Actions::Delete != event.ActionType || !event.Info.isDirectory() )
			continue;
		// Where it can be held from: its Delete, or its destination.
		const size_t from = Moves::None == move ? i : move;
		const bool holdable =
			NULL != event.Owner && NULL != mEvents[from].Owner && from >= mReleased;
		std::string path( event.Info.Filepath.substr( 0, directoryLength( event.Info.Filepath ) ) );
		if ( !holdable )
			stayingDirectories.insert( std::move( path ) );
		else if ( i >= mReleased )
			leftDirectories.emplace( std::move( path ), from );
	}
	auto inStayingDirectory = [&]( const std::string& source ) {
		if ( stayingDirectories.empty() )
			return false;
		for ( size_t slash = source.find( FileSystem::getOSSlash(), 1 );
			  slash != std::string::npos && slash + 1 < source.size();
			  slash = source.find( FileSystem::getOSSlash(), slash + 1 ) )
			if ( stayingDirectories.count( source.substr( 0, slash ) ) )
				return true;
		return false;
	};
	// The directories each move's source is in, by the watch of the move's destination, latest
	// destination first: holding the watch from a position holds those of its moves from there,
	// and with them their directories' watches. Each link is followed once.
	std::vector<HoldLink>& links = mScratch.HoldLinks;
	links.clear();
	for ( size_t i = mReleased; i < mEvents.size() && !leftDirectories.empty(); i++ ) {
		const size_t move = moves.MoveOf[i];
		if ( Actions::Delete != mEvents[i].ActionType || Moves::None == move || move == i ||
			 move < mReleased || NULL == mEvents[move].Owner )
			continue;
		const std::string& source = mEvents[i].Info.Filepath;
		for ( size_t slash = source.find( FileSystem::getOSSlash(), 1 );
			  slash != std::string::npos && slash + 1 < source.size();
			  slash = source.find( FileSystem::getOSSlash(), slash + 1 ) ) {
			auto directory = leftDirectories.find( source.substr( 0, slash ) );
			if ( directory != leftDirectories.end() )
				links.push_back( { mEvents[move].Owner, move, directory->second } );
		}
	}
	// A move is held with the earlier events of its source's watch that change the entry, or
	// what is inside it: delivered now, its Moved event would have taken them away from the
	// path they name. Unrelated held events do not hold it.
	leftDirectories.clear();
	for ( size_t i = mReleased; i < mEvents.size(); i++ ) {
		const size_t move = moves.MoveOf[i];
		if ( Actions::Delete != mEvents[i].ActionType || Moves::None == move || move == i ||
			 move < mReleased || moves.SourceOf[move] != i || NULL == mEvents[i].Owner ||
			 NULL == mEvents[move].Owner )
			continue;
		const std::string& path = mEvents[i].Info.Filepath;
		leftDirectories.emplace( path.substr( 0, directoryLength( path ) ), i );
	}
	if ( !leftDirectories.empty() ) {
		for ( size_t j = mReleased; j < mEvents.size(); j++ ) {
			const Event& event = mEvents[j];
			if ( NULL == event.Owner )
				continue;
			const std::string& path = event.Info.Filepath;
			const size_t length = directoryLength( path );
			for ( size_t end = length; end != std::string::npos && end > 0;
				  end = path.rfind( FileSystem::getOSSlash(), end - 1 ) ) {
				auto source = leftDirectories.find( path.substr( 0, end ) );
				if ( source == leftDirectories.end() )
					continue;
				const size_t i = source->second;
				if ( j < i && event.Owner == mEvents[i].Owner &&
					 moves.MoveOf[j] != moves.MoveOf[i] )
					links.push_back( { event.Owner, j, moves.MoveOf[i] } );
			}
		}
	}
	// An incoming move (or a Modified) can precede its new parent's Add in scan order. If
	// holding another watch holds that parent, hold these earlier events with it too. Reuse
	// the source-directory index now that its links have been built; none point into the map.
	leftDirectories.clear();
	for ( size_t i = mReleased; i < mEvents.size(); i++ ) {
		if ( moves.MoveOf[i] == i && mEvents[i].Info.isDirectory() && mEvents[i].Owner ) {
			const std::string& path = mEvents[i].Info.Filepath;
			leftDirectories.emplace( path.substr( 0, directoryLength( path ) ), i );
		}
	}
	if ( !leftDirectories.empty() ) {
		NearestDirectory<size_t> arriving( leftDirectories, Moves::None );
		for ( size_t i = mReleased; i < mEvents.size(); i++ ) {
			if ( NULL == mEvents[i].Owner )
				continue;
			const size_t parent = arriving.of( mEvents[i].Info.Filepath );
			if ( Moves::None == parent || mEvents[i].Owner != mEvents[parent].Owner )
				continue;
			if ( Actions::Delete != mEvents[i].ActionType && i < parent ) {
				links.push_back( { mEvents[parent].Owner, parent, i } );
			} else if ( Actions::Delete == mEvents[i].ActionType && i > parent ) {
				// A move out of the arriving tree names its new path. If its arrival is held,
				// the move's destination must wait too, even in another registration.
				const size_t move = moves.MoveOf[i];
				if ( Moves::None != move && move != i && mEvents[move].Owner )
					links.push_back( { mEvents[parent].Owner, parent, move } );
			}
		}
	}
	std::sort( links.begin(), links.end(), []( const HoldLink& a, const HoldLink& b ) {
		return a.Owner != b.Owner ? std::less<Watcher*>()( a.Owner, b.Owner ) : a.Move > b.Move;
	} );
	// By watch, its links not followed yet: from the first to the end of its own.
	std::unordered_map<Watcher*, std::pair<size_t, size_t>> pending;
	for ( size_t l = 0; l < links.size(); l++ ) {
		auto range = pending.emplace( links[l].Owner, std::make_pair( l, l ) ).first;
		range->second.second = l + 1;
	}
	std::vector<Watcher*> worklist;
	if ( !pending.empty() )
		for ( const auto& hold : holdFrom )
			worklist.push_back( hold.first );
	while ( !worklist.empty() ) {
		Watcher* watcher = worklist.back();
		worklist.pop_back();
		auto range = pending.find( watcher );
		if ( range == pending.end() )
			continue;
		const size_t from = holdFrom.find( watcher )->second;
		for ( size_t& l = range->second.first; l < range->second.second && links[l].Move >= from;
			  l++ ) {
			const size_t event = links[l].Event;
			if ( inHeldRange( event ) )
				continue;
			Watcher* owner = mEvents[event].Owner;
			auto hold = holdFrom.find( owner );
			if ( hold == holdFrom.end() )
				holdFrom.emplace( owner, event );
			else if ( event < hold->second )
				hold->second = event;
			worklist.push_back( owner );
		}
	}
	// A directory whose Delete was released from the previous pass, its move not held again,
	// stays too: a move out of it falls apart, its source delivered with the directory.
	for ( size_t i = 0; i < mReleased && i < mEvents.size(); i++ ) {
		const Event& event = mEvents[i];
		const size_t move = moves.MoveOf[i];
		if ( Actions::Delete == event.ActionType && event.Info.isDirectory() &&
			 !inHeldRange( Moves::None == move ? i : move ) )
			stayingDirectories.insert(
				event.Info.Filepath.substr( 0, directoryLength( event.Info.Filepath ) ) );
	}
	// A complete move follows its destination, where its Moved event is delivered. Held, it
	// still pairs on the next pass. A released event can be held once more this way, but
	// not after: its destination is then released too.
	std::vector<Event>& kept = mScratch.Events;
	kept.clear();
	kept.reserve( mEvents.size() );
	// The released events kept stay first: count them, positions below change.
	size_t keptReleased = 0, keptScanned = 0;
	for ( size_t i = 0; i < mEvents.size(); i++ ) {
		size_t move = moves.MoveOf[i];
		if ( inHeldRange( move == Moves::None ? i : move ) &&
			 !( Moves::None != move && move != i && Actions::Delete == mEvents[i].ActionType &&
				inStayingDirectory( mEvents[i].Info.Filepath ) ) )
			mHeld.push_back( std::move( mEvents[i] ) );
		else {
			if ( i < mPassReleased )
				keptReleased++;
			if ( i < mPassScanned )
				keptScanned++;
			kept.push_back( std::move( mEvents[i] ) );
		}
	}
	mPassReleased = keptReleased;
	mPassScanned = keptScanned;
	mEvents.swap( kept );
	kept.clear();
	return true;
}

bool FileActionBatch::relocatedDestination( size_t move, std::string& directory ) {
	std::vector<size_t>& steps = mScratch.HeldRenames;
	steps.clear();
	// An arrival of this pass was where its scan found it, unless a rescan during the pass found
	// it renamed since: then that rename, collected after the pass's scans, moved it on.
	const bool arrivedNow = move >= mPassReleased;
	if ( arrivedNow && mEvents.size() <= std::max( move + 1, mPassScanned ) )
		return false;
	// Reuse the delivery index. Rescans only append events; holding changes their positions
	// and resets it.
	auto& renames = mScratch.RenamesTo;
	const size_t count = mEvents.size() + mHeld.size();
	for ( size_t i = mScratch.IndexedRenameEvents; i < count; ++i ) {
		const Event& event = i < mEvents.size() ? mEvents[i] : mHeld[i - mEvents.size()];
		if ( Actions::Moved != event.ActionType || !event.Info.isDirectory() || event.Canceled ||
			 event.Superseded || event.OldFilename.empty() )
			continue;
		std::string from =
			event.OldFilename[0] == FileSystem::getOSSlash()
				? event.OldFilename
				: FileSystem::pathRemoveFileName( event.Info.Filepath ) + event.OldFilename;
		from.resize( directoryLength( from ) );
		renames[std::move( from )].push_back( i );
	}
	mScratch.IndexedRenameEvents = count;
	if ( renames.empty() )
		return false;
	const Event& arrival = mEvents[move];
	std::string path( arrival.Info.Filepath, 0, directoryLength( arrival.Info.Filepath ) );
	bool changed = false;
	// A rename held with the arrival still follows it: both paths can already be stale when
	// they are released. Ignore only renames preceding this arrival, not all released ones.
	for ( size_t after = arrivedNow ? std::max( move + 1, mPassScanned ) : move + 1;; ) {
		size_t next = Moves::None, length = 0;
		for ( size_t end = path.size(); end != std::string::npos && end > 0;
			  end = path.rfind( FileSystem::getOSSlash(), end - 1 ) ) {
			auto found = renames.find( path.substr( 0, end ) );
			if ( found == renames.end() )
				continue;
			for ( auto position =
					  std::lower_bound( found->second.begin(), found->second.end(), after );
				  position != found->second.end(); ++position ) {
				const size_t i = *position;
				// Held from an earlier pass: before this pass's arrival.
				if ( arrivedNow && i >= mEvents.size() )
					break;
				const Event& event = i < mEvents.size() ? mEvents[i] : mHeld[i - mEvents.size()];
				if ( event.Owner != arrival.Owner ||
					 ( end == path.size() && !event.Info.sameInode( arrival.Info ) ) )
					continue;
				if ( next == Moves::None || i < next ) {
					next = i;
					length = end;
				}
				break;
			}
		}
		if ( next == Moves::None )
			break;
		const Event& rename = next < mEvents.size() ? mEvents[next] : mHeld[next - mEvents.size()];
		const std::string& to = rename.Info.Filepath;
		path.replace( 0, length, to, 0, directoryLength( to ) );
		steps.push_back( next );
		after = next + 1;
		changed = true;
	}
	if ( changed )
		directory = std::move( path );
	return changed;
}

bool FileActionBatch::departedTree( size_t move, std::vector<const FileInfo*>* entries ) {
	const Event& destination = mEvents[move];
	const std::string& root = destination.Info.Filepath;
	const size_t length = directoryLength( root );
	// The destination watch's Deletes collected after the arrival: in this pass's events, or
	// held from them to the next pass.
	auto collected = [&]( size_t i ) -> const Event* {
		if ( i < mEvents.size() )
			return i > move ? &mEvents[i] : NULL;
		const Event& held = mHeld[i - mEvents.size()];
		return held.Released ? NULL : &held;
	};
	auto deleted = [&]( const Event* event ) {
		return NULL != event && Actions::Delete == event->ActionType && !event->Canceled &&
			   event->Owner == destination.Owner && event->Info.Inode != 0;
	};
	const size_t count = mEvents.size() + mHeld.size();
	bool departed = false;
	for ( size_t i = 0; i < count && !departed; i++ ) {
		const Event* event = collected( i );
		departed = deleted( event ) && event->Info.identity() == destination.Info.identity() &&
				   directoryLength( event->Info.Filepath ) == length &&
				   0 == event->Info.Filepath.compare( 0, length, root, 0, length );
	}
	if ( !departed || NULL == entries )
		return departed;
	for ( size_t i = 0; i < count; i++ ) {
		const Event* event = collected( i );
		if ( deleted( event ) && event->Info.Filepath.size() > length + 1 &&
			 event->Info.Filepath[length] == FileSystem::getOSSlash() &&
			 event->Info.Filepath.compare( 0, length, root, 0, length ) == 0 )
			entries->push_back( &event->Info );
	}
	return true;
}

bool FileActionBatch::destinationTree( size_t move, std::vector<const FileInfo*>& entries ) {
	const Event& destination = mEvents[move];
	if ( NULL == destination.Owner )
		return false;
	std::string relocated;
	const bool rootMoved = relocatedDestination( move, relocated );
	const size_t begin = entries.size();
	if ( !destination.Owner->collectTree( rootMoved ? relocated : destination.Info.Filepath,
										  &entries ) )
		// Gone from its watch since it was scanned there: its tree is in the watch's Deletes.
		return !rootMoved && departedTree( move, &entries );
	if ( move >= mPassReleased )
		return true;
	const std::string& root = rootMoved ? relocated : destination.Info.Filepath;
	size_t length = directoryLength( root );
	const size_t renamedAt = rootMoved ? mScratch.HeldRenames.front() : Moves::None;
	auto eventAt = [&]( size_t i ) -> const Event& {
		return i < mEvents.size() ? mEvents[i] : mHeld[i - mEvents.size()];
	};
	auto inside = [&]( const Event& event, size_t position ) {
		// Changes following a rename held with the arrival are delivered at its new path,
		// after that rename. Do not also report them in the arrival's comparison.
		return ( !event.Released || position > renamedAt ) && event.Owner == destination.Owner &&
			   ( Actions::Add == event.ActionType || Actions::Delete == event.ActionType ||
				 Actions::Moved == event.ActionType ) &&
			   event.Info.Filepath.size() > length + 1 &&
			   event.Info.Filepath[length] == FileSystem::getOSSlash() &&
			   event.Info.Filepath.compare( 0, length, root, 0, length ) == 0;
	};
	bool changed = rootMoved;
	const size_t count = mEvents.size() + mHeld.size();
	for ( size_t i = 0; i < count && !changed; i++ )
		changed = inside( eventAt( i ), i );
	if ( !changed )
		return true;
	// Relative paths keep a rename of the root (or its parent) constant time: the tree's
	// keys do not change. Ordered: the entries below an interior directory are one range.
	std::map<std::string, const FileInfo*>& tree = mScratch.TreeAtHold;
	tree.clear();
	// The entries renamed since, at their names before. The tree changes found point to them
	// until the pass is delivered: kept for the pass, in a deque, where they do not move.
	std::deque<FileInfo>& renamed = mScratch.RenamedAtHold;
	for ( size_t i = begin; i < entries.size(); i++ ) {
		const std::string& path = entries[i]->Filepath;
		const size_t pathLength = directoryLength( path );
		// Followed symlinks can contribute snapshots outside this tree. Like the comparison,
		// exclude them before interpreting paths relative to this root.
		if ( pathLength <= length || path[length] != FileSystem::getOSSlash() ||
			 path.compare( 0, length, root, 0, length ) != 0 )
			continue;
		tree[path.substr( length + 1, pathLength - length - 1 )] = entries[i];
	}
	// The entries below a directory, which go with it: those found after it was added were not
	// there before, and those of a renamed one were below its old name.
	std::vector<std::pair<std::string, const FileInfo*>>& below = mScratch.BelowAtHold;
	auto takeBelow = [&]( const std::string& directory ) {
		below.clear();
		const std::string prefix( directory + FileSystem::getOSSlash() );
		auto first = tree.lower_bound( prefix );
		auto last = first;
		for ( ; last != tree.end() && 0 == last->first.compare( 0, prefix.size(), prefix ); ++last )
			below.emplace_back( last->first.substr( prefix.size() ), last->second );
		tree.erase( first, last );
	};
	const std::vector<size_t>& rootRenames = mScratch.HeldRenames;
	size_t rootRename = rootRenames.size();
	// Held new changes follow this registration's kept events. Undo them too: they are
	// delivered on a later pass, not changes that the arrival comparison may report now.
	for ( size_t i = count; i-- > 0; ) {
		const Event& event = eventAt( i );
		const std::string& to = event.Info.Filepath;
		const size_t toLength = directoryLength( to );
		if ( rootRename && rootRenames[rootRename - 1] == i ) {
			const std::string from =
				!event.OldFilename.empty() && event.OldFilename[0] == FileSystem::getOSSlash()
					? event.OldFilename
					: FileSystem::pathRemoveFileName( event.Info.Filepath ) + event.OldFilename;
			relocated.replace( 0, toLength, from, 0, directoryLength( from ) );
			length = root.size();
			--rootRename;
			continue;
		}
		if ( !inside( event, i ) )
			continue;
		const std::string path = event.Info.Filepath.substr(
			length + 1, directoryLength( event.Info.Filepath ) - length - 1 );
		if ( Actions::Add == event.ActionType ) {
			tree.erase( path );
			if ( event.Info.isDirectory() )
				takeBelow( path );
		} else if ( Actions::Delete == event.ActionType ) {
			tree[path] = &event.Info;
		} else {
			// Renamed in its directory, the old name relative to it. Metadata is borrowed until
			// final paths are materialized, so repeated renames copy no FileInfo or full path.
			tree.erase( path );
			const std::string old =
				path.substr( 0, path.find_last_of( FileSystem::getOSSlash() ) + 1 ) +
				event.OldFilename;
			tree[old] = &event.Info;
			if ( !event.Info.isDirectory() )
				continue;
			takeBelow( path );
			for ( const auto& entry : below )
				tree[old + FileSystem::getOSSlash() + entry.first] = entry.second;
		}
	}
	entries.resize( begin );
	const size_t rootLength = directoryLength( destination.Info.Filepath );
	for ( const auto& entry : tree ) {
		const std::string& path = entry.second->Filepath;
		if ( path.size() == rootLength + 1 + entry.first.size() &&
			 path.compare( 0, rootLength, destination.Info.Filepath, 0, rootLength ) == 0 &&
			 path[rootLength] == FileSystem::getOSSlash() &&
			 path.compare( rootLength + 1, std::string::npos, entry.first ) == 0 ) {
			entries.push_back( entry.second );
		} else {
			renamed.push_back( *entry.second );
			renamed.back().Filepath.assign( destination.Info.Filepath, 0, rootLength );
			renamed.back().Filepath += FileSystem::getOSSlash();
			renamed.back().Filepath += entry.first;
			entries.push_back( &renamed.back() );
		}
	}
	return true;
}

void FileActionBatch::dropDeletesNamedLater( Moves& moves, size_t move, TreeChanges& changes ) {
	// The events after the move, of its registration, that are delivered on their own and name
	// paths inside the tree: collected before a rescan of the pass found some of it gone.
	const Event& arrival = mEvents[move];
	const std::string& root = changes.DestinationRoot;
	std::vector<size_t>& later = mScratch.NamedLater;
	later.clear();
	for ( size_t j = move + 1; j < mEvents.size(); j++ ) {
		const Event& event = mEvents[j];
		if ( event.Owner == arrival.Owner && !event.Canceled && moves.MoveOf[j] != move &&
			 event.Info.Filepath.size() > root.size() &&
			 event.Info.Filepath[root.size()] == FileSystem::getOSSlash() &&
			 0 == event.Info.Filepath.compare( 0, root.size(), root ) )
			later.push_back( j );
	}
	if ( later.empty() )
		return;
	auto within = []( const std::string& path, const std::string& directory ) {
		const size_t length = directoryLength( directory );
		return directoryLength( path ) >= length &&
			   0 == path.compare( 0, length, directory, 0, length ) &&
			   ( directoryLength( path ) == length || path[length] == FileSystem::getOSSlash() );
	};
	// A Delete they name is the rescan's own, delivered at its position, after them, with what
	// is inside it: the tree's changes no longer report it.
	std::vector<std::string>& dropped = mScratch.DroppedDeletes;
	dropped.clear();
	for ( const TreeChange& change : changes.Changes ) {
		if ( Actions::Delete != change.ActionType )
			continue;
		const std::string path = changes.pathFor( change );
		size_t last = Moves::None;
		for ( size_t j : later )
			if ( within( mEvents[j].Info.Filepath, path ) )
				last = j;
		if ( Moves::None == last )
			continue;
		for ( size_t k = last + 1; k < mEvents.size(); k++ ) {
			const Event& event = mEvents[k];
			if ( moves.MoveOf[k] == move && Actions::Delete == event.ActionType &&
				 event.Info.identity() == change.Entry->identity() &&
				 samePath( event.Info.Filepath, path ) ) {
				dropped.push_back( path );
				break;
			}
		}
	}
	if ( dropped.empty() )
		return;
	auto inDropped = [&]( const std::string& path ) {
		for ( const std::string& directory : dropped )
			if ( within( path, directory ) )
				return true;
		return false;
	};
	changes.Changes.erase( std::remove_if( changes.Changes.begin(), changes.Changes.end(),
										   [&]( const TreeChange& change ) {
											   return Actions::Delete == change.ActionType &&
													  inDropped( changes.pathFor( change ) );
										   } ),
						   changes.Changes.end() );
	for ( size_t k = move + 1; k < mEvents.size(); k++ )
		if ( moves.MoveOf[k] == move && Actions::Delete == mEvents[k].ActionType &&
			 inDropped( mEvents[k].Info.Filepath ) )
			moves.MoveOf[k] = Moves::None;
}

bool FileActionBatch::rescanBeforeMovedTrees( const Moves& moves ) {
	std::vector<bool>& rescanned = mScratch.Rescanned;
	const size_t count = rescanned.size();
	// The segments before the last one with a compared directory move whose tree lost entries.
	size_t before = 0;
	std::unordered_map<std::string, FileIdentity> roots;
	bool rootsFound = false;
	for ( size_t move : moves.Reconciled ) {
		size_t s = 0;
		while ( s < count && !( mSegments[s].Begin <= move && move < mSegments[s].End ) )
			s++;
		if ( s >= count || s <= before )
			continue;
		if ( !rootsFound ) {
			roots = evidenceRoots();
			rootsFound = true;
		}
		if ( movedTreeLostEntries( moves, move, roots ) )
			before = s;
	}
	bool any = false;
	for ( size_t s = 0; s < before; s++ ) {
		// Copied, a rescan adds a segment.
		const Segment segment = mSegments[s];
		if ( rescanned[s] || NULL == segment.Owner )
			continue;
		size_t begin = mEvents.size();
		segment.Owner->watch();
		addHalves( begin );
		addSegment( segment.Owner, begin );
		rescanned[s] = true;
		any = true;
	}
	return any;
}

bool FileActionBatch::movedTreeLostEntries(
	const Moves& moves, size_t move, const std::unordered_map<std::string, FileIdentity>& roots ) {
	const Event& destination = mEvents[move];
	const Event& source = mEvents[moves.SourceOf[move]];
	// The evidence of the directory's own tree, or of the tree it left, below it.
	auto tree = mSourceTrees.find( source.Info.identity() );
	if ( tree == mSourceTrees.end() )
		tree =
			mSourceTrees.find( enclosingRoot( roots, source.Info.Filepath, FileIdentity( 0, 0 ) ) );
	if ( tree == mSourceTrees.end() || NULL == destination.Owner )
		return false;
	std::vector<const FileInfo*>& arrived = mScratch.Arrived;
	arrived.clear();
	if ( !destinationTree( move, arrived ) )
		return false;
	std::vector<FileIdentity>& identities = mScratch.ArrivedIdentities;
	identities.clear();
	for ( const FileInfo* entry : arrived )
		if ( entry->Inode != 0 )
			identities.push_back( entry->identity() );
	std::sort( identities.begin(), identities.end() );

	const std::string& root = source.Info.Filepath;
	const size_t length = directoryLength( root );
	for ( const FileInfoList& list : tree->second ) {
		for ( const FileInfo& entry : list ) {
			if ( entry.Inode == 0 || entry.Filepath.size() <= length + 1 ||
				 entry.Filepath[length] != FileSystem::getOSSlash() ||
				 entry.Filepath.compare( 0, length, root, 0, length ) != 0 )
				continue;
			const FileIdentity identity = entry.identity();
			if ( !std::binary_search( identities.begin(), identities.end(), identity ) &&
				 !halvesOf( identity ).Added )
				return true;
		}
	}
	return false;
}

void FileActionBatch::finishPass() {
	mPassScanned = mEvents.size();
	mScratch.RenamedAtHold.clear();
	mScratch.RenamesTo.clear();
	mScratch.IndexedRenameEvents = 0;
	addHalves( 0 );
	bool unpaired = false;
	mScratch.HalvesSeen.forEach(
		[&unpaired]( const Halves& halves ) { unpaired = unpaired || !halves.paired(); } );
	if ( unpaired )
		rescanMoveSources();
	else
		mScratch.Rescanned.assign( mSegments.size(), false );

	Moves& moves = mMoves;
	bool hasMoves = matchMoves( moves );
	bool refreshed = hasMoves && rescanArrivingTrees( moves );
	if ( refreshed )
		hasMoves = matchMoves( moves );
	if ( hasMoves && rescanBeforeMovedTrees( moves ) ) {
		refreshed = true;
		hasMoves = matchMoves( moves );
	}
	if ( refreshed ) {
		mScratch.HalvesSeen.forEach(
			[&unpaired]( const Halves& halves ) { unpaired = unpaired || !halves.paired(); } );
	}
	if ( unpaired && holdMoveSources( moves ) ) {
		mScratch.RenamesTo.clear();
		mScratch.IndexedRenameEvents = 0;
		hasMoves = matchMoves( moves );
	}
	mSegments.clear();
	mReleased = 0;
	if ( hasMoves ) {
		followEnclosingMoves( moves );
		mScratch.RenamesTo.clear();
		mScratch.IndexedRenameEvents = 0;
		reconcileTrees( moves );
	}
	const size_t events = mEvents.size();
	deliver( NULL, hasMoves ? &moves : NULL );
	pruneSourceTrees();
	releaseScratch( events );
}

bool FileActionBatch::matchMoves( Moves& moves ) {
	moves.MoveOf.assign( mEvents.size(), Moves::None );
	moves.SourceOf.assign( mEvents.size(), Moves::None );
	moves.Reconciled.clear();
	moves.Followers.clear();
	moves.Within.clear();
	bool hasAdd = false;
	bool hasDelete = false;
	for ( const Event& event : mEvents ) {
		if ( event.Info.Inode == 0 )
			continue;
		hasAdd |= event.ActionType == Actions::Add;
		hasDelete |= event.ActionType == Actions::Delete;
		if ( hasAdd && hasDelete )
			break;
	}
	if ( !hasAdd || !hasDelete )
		return false;

	// The Adds and Deletes of each identity.
	IdentityTable<Candidates>& candidates = mScratch.MoveCandidates;
	candidates.clear();
	for ( size_t i = 0; i < mEvents.size(); i++ ) {
		const Event& event = mEvents[i];
		if ( event.Info.Inode == 0 ||
			 ( event.ActionType != Actions::Add && event.ActionType != Actions::Delete ) )
			continue;
		Candidates& identity = candidates[event.Info.identity()];
		if ( event.ActionType == Actions::Add ) {
			if ( identity.Added > 0 &&
				 !samePath( event.Info.Filepath, mEvents[identity.Created].Info.Filepath ) )
				identity.AddsApart = true;
			identity.Added++;
			identity.Created = i;
		} else {
			if ( identity.Deleted > 0 &&
				 !samePath( event.Info.Filepath, mEvents[identity.Removed].Info.Filepath ) )
				identity.DeletesApart = true;
			identity.Deleted++;
			identity.Removed = i;
		}
	}

	// Registrations nested in one another report the same halves, at the same paths: each one
	// reporting both halves gets the move, and one covering only one path keeps its half.
	std::vector<std::pair<size_t, size_t>>& nestedPairs = mScratch.NestedPairs;
	nestedPairs.clear();
	auto nested = []( const Candidates& identity ) {
		return identity.Added > 0 && identity.Deleted > 0 &&
			   ( identity.Added > 1 || identity.Deleted > 1 ) && !identity.AddsApart &&
			   !identity.DeletesApart;
	};
	bool anyNested = false;
	candidates.forEach( [&]( const Candidates& identity ) { anyNested |= nested( identity ); } );
	if ( anyNested ) {
		std::vector<size_t>& halves = mScratch.NestedHalves;
		halves.clear();
		for ( size_t i = 0; i < mEvents.size(); i++ ) {
			const Event& event = mEvents[i];
			if ( event.Info.Inode != 0 && NULL != event.Owner &&
				 ( event.ActionType == Actions::Add || event.ActionType == Actions::Delete ) &&
				 nested( candidates[event.Info.identity()] ) )
				halves.push_back( i );
		}
		// By identity, then registration, in collection order.
		std::stable_sort( halves.begin(), halves.end(), [&]( size_t a, size_t b ) {
			const FileIdentity aIdentity = mEvents[a].Info.identity();
			const FileIdentity bIdentity = mEvents[b].Info.identity();
			if ( aIdentity < bIdentity || bIdentity < aIdentity )
				return aIdentity < bIdentity;
			return std::less<const Watcher*>()( mEvents[a].Owner, mEvents[b].Owner );
		} );
		for ( size_t begin = 0; begin < halves.size(); ) {
			const Event& first = mEvents[halves[begin]];
			size_t end = begin, adds = 0, deletes = 0, created = 0, removed = 0;
			for ( ; end < halves.size() && mEvents[halves[end]].Owner == first.Owner &&
					!( mEvents[halves[end]].Info.identity() < first.Info.identity() ||
					   first.Info.identity() < mEvents[halves[end]].Info.identity() );
				  end++ ) {
				if ( mEvents[halves[end]].ActionType == Actions::Add ) {
					adds++;
					created = halves[end];
				} else {
					deletes++;
					removed = halves[end];
				}
			}
			if ( adds == 1 && deletes == 1 )
				nestedPairs.emplace_back( created, removed );
			begin = end;
		}
	}

	// An entry a watch renamed, after the Add of its identity, to where it is then deleted from
	// did not leave from there for the Add: it came back from it. Such an Add and Delete are no
	// move of their own.
	for ( size_t i = 0; i < mEvents.size(); i++ ) {
		const Event& event = mEvents[i];
		if ( event.Info.Inode == 0 || event.ActionType != Actions::Moved )
			continue;
		const Candidates* found = candidates.find( event.Info.identity() );
		if ( found && found->Added == 1 && found->Deleted == 1 && found->Created < i &&
			 i < found->Removed &&
			 samePath( event.Info.Filepath, mEvents[found->Removed].Info.Filepath ) )
			candidates[event.Info.identity()].RenamedInBetween = true;
	}

	// The Add and Delete positions of each identity with one of each. Directories come first,
	// outermost first, by destination path: a moved directory claims the events inside it
	// before the moves nested in it are considered. Then the rest, in collection order.
	std::vector<std::pair<size_t, size_t>>& pairs = mScratch.Pairs;
	pairs.clear();
	// Halves of two registrations are one move only when neither covers the other's path: one
	// that does reports that half itself, and the other's half is that registration's own.
	auto ownHalves = [&]( size_t created, size_t removed ) {
		const Watcher* adding = mEvents[created].Owner;
		const Watcher* removing = mEvents[removed].Owner;
		return adding == removing ||
			   ( !covers( adding, mEvents[removed].Info.Filepath ) &&
				 !covers( removing, mEvents[created].Info.Filepath ) );
	};
	candidates.forEach( [&]( const Candidates& identity ) {
		if ( identity.Added == 1 && identity.Deleted == 1 && !identity.RenamedInBetween &&
			 !mEvents[identity.Removed].Untracked && ownHalves( identity.Created, identity.Removed ) )
			pairs.emplace_back( identity.Created, identity.Removed );
	} );
	for ( const auto& pair : nestedPairs )
		if ( !mEvents[pair.second].Untracked )
			pairs.push_back( pair );
	std::sort( pairs.begin(), pairs.end(),
			   [&]( const std::pair<size_t, size_t>& a, const std::pair<size_t, size_t>& b ) {
				   const bool aDirectory = mEvents[a.second].Info.isDirectory();
				   const bool bDirectory = mEvents[b.second].Info.isDirectory();
				   if ( aDirectory != bDirectory )
					   return aDirectory;
				   if ( aDirectory ) {
					   const int order =
						   mEvents[a.first].Info.Filepath.compare( mEvents[b.first].Info.Filepath );
					   if ( order != 0 )
						   return order < 0;
				   }
				   return a.first < b.first;
			   } );

	// The moved directories, by the registration reporting the half, then by their paths without
	// a final separator, at the source and at the destination. The events of that registration
	// inside a moved directory belong to the deepest one, unless part of another move: a
	// directory renamed or relocated inside a tree moved as a whole takes its contents back from
	// it. Those of a registration nested in it are its own.
	typedef std::map<const Watcher*, std::unordered_map<std::string, size_t>> MovedDirectories;
	MovedDirectories movedSources, movedDestinations;
	auto enclosingMove = []( const MovedDirectories& moved, const Event& event ) {
		auto owned = moved.find( event.Owner );
		return owned == moved.end() ? Moves::None
									: enclosingRoot( owned->second, event.Info.Filepath, Moves::None );
	};

	// Whether an entry keeps its path relative to the directory move that encloses both of its
	// halves: then that move's Moved event reports it. A rename or relocation inside the moved
	// tree does not, and is a move of its own.
	auto keepsRelativePath = [&]( size_t enclosing, size_t deleted, size_t created ) {
		// Lengths of the enclosing move's paths, without a trailing separator.
		auto length = []( const std::string& directory ) {
			return directory.empty() || directory.back() != FileSystem::getOSSlash()
					   ? directory.size()
					   : directory.size() - 1;
		};
		const size_t sourceLength = length( mEvents[moves.SourceOf[enclosing]].Info.Filepath );
		const size_t destinationLength = length( mEvents[enclosing].Info.Filepath );
		return mEvents[deleted].Info.Filepath.compare( sourceLength, std::string::npos,
													   mEvents[created].Info.Filepath,
													   destinationLength, std::string::npos ) == 0;
	};

	// Whether a directory move's trees can be compared: the source left evidence of its tree,
	// and the destination watches inside the directory. Then its comparison reports the moves
	// nested in it.
	const std::unordered_map<std::string, FileIdentity> roots = evidenceRoots();
	const FileIdentity noIdentity( 0, 0 );
	auto comparesTrees = [&]( size_t deleted, size_t created ) {
		const Event& destination = mEvents[created];
		const Event& source = mEvents[deleted];
		if ( !mSourceTrees.count( source.Info.identity() ) &&
			 enclosingRoot( roots, source.Info.Filepath, noIdentity ) == noIdentity )
			return false;
		if ( NULL == destination.Owner || destination.Canceled )
			return false;
		std::string relocated;
		const bool rootMoved = relocatedDestination( created, relocated );
		return destination.Owner->collectTree( rootMoved ? relocated : destination.Info.Filepath,
											   NULL ) ||
			   ( !rootMoved && departedTree( created, NULL ) );
	};
	std::vector<bool> comparedTrees;
	// A destination can install an arriving directory, then rescan it again in this pass.
	// Its later Deletes (and pairs made from them) describe changes in the arriving tree,
	// already covered by its comparison, not entries that occupied the destination before it.
	auto arrivedInComparedTree = [&]( size_t position ) {
		if ( comparedTrees.empty() )
			return Moves::None;
		const size_t move = enclosingMove( movedDestinations, mEvents[position] );
		return Moves::None != move && comparedTrees[move] &&
					   ( move >= mPassReleased ||
						 ( mEvents[position].ArrivalChange && position < mPassReleased ) ) &&
					   move < position && mEvents[position].Owner == mEvents[move].Owner
				   ? move
				   : Moves::None;
	};

	// The Adds by path, without a final separator: within one registration, a move's source path
	// taken by another entry before the move's destination was reached. Its listener would get
	// that entry first, then the move from where it is.
	std::unordered_map<std::string, std::vector<size_t>>& addsAt = mScratch.AddsAt;
	addsAt.clear();
	bool addsIndexed = false;
	auto sourceTaken = [&]( size_t deleted, size_t created ) {
		const Event& source = mEvents[deleted];
		if ( NULL == source.Owner || source.Owner != mEvents[created].Owner )
			return false;
		if ( !addsIndexed ) {
			addsIndexed = true;
			for ( size_t i = 0; i < mEvents.size(); i++ )
				if ( Actions::Add == mEvents[i].ActionType && NULL != mEvents[i].Owner )
					addsAt[mEvents[i].Info.Filepath.substr(
							   0, directoryLength( mEvents[i].Info.Filepath ) )]
						.push_back( i );
		}
		auto adds = addsAt.find(
			source.Info.Filepath.substr( 0, directoryLength( source.Info.Filepath ) ) );
		if ( adds == addsAt.end() )
			return false;
		for ( size_t add : adds->second )
			if ( add < created && mEvents[add].Owner == source.Owner )
				return true;
		return false;
	};

	bool hasMove = false;
	size_t firstArrival = mEvents.size();
	for ( const auto& pair : pairs ) {
		const size_t created = pair.first;
		const size_t deleted = pair.second;
		if ( Moves::None != arrivedInComparedTree( deleted ) )
			continue;
		const size_t enclosingSource = enclosingMove( movedSources, mEvents[deleted] );
		const size_t enclosingDestination = enclosingMove( movedDestinations, mEvents[created] );
		if ( Moves::None != enclosingSource && enclosingSource == enclosingDestination &&
			 ( ( !comparedTrees.empty() && comparedTrees[enclosingSource] ) ||
			   keepsRelativePath( enclosingSource, deleted, created ) ) )
			continue;
		const Event& source = mEvents[deleted];
		const Event& destination = mEvents[created];
		// Halves in one directory too: its snapshot pairs a rename there only when the entry did
		// not change, while a directory whose contents changed is still the same directory. Not
		// at one path: an entry added and deleted there was not renamed.
		const size_t sourceLength = directoryLength( source.Info.Filepath );
		if ( ( sourceLength == directoryLength( destination.Info.Filepath ) &&
			   0 == source.Info.Filepath.compare( 0, sourceLength, destination.Info.Filepath, 0,
												  sourceLength ) ) ||
			 !source.Info.sameInode( destination.Info ) ||
			 ( source.Info.isRegularFile() &&
			   ( source.Info.LinkCount != 1 || destination.Info.LinkCount != 1 ) ) ||
			 !metadataMatches( source.Info, destination.Info ) || sourceTaken( deleted, created ) )
			continue;

		if ( enclosingDestination != Moves::None && !comparedTrees.empty() &&
			 comparedTrees[enclosingDestination] &&
			 destination.Owner == mEvents[enclosingDestination].Owner ) {
			// The enclosing move carries an entry already in its source snapshot. Its Add
			// may have been reported in a previous pass, before this source Delete arrived:
			// pairing that Delete now would move onto the already-reported arrival.
			const Event& parentSource = mEvents[moves.SourceOf[enclosingDestination]];
			FileIdentity tree = parentSource.Info.identity();
			if ( !mSourceTrees.count( tree ) ) {
				tree = enclosingRoot( roots, parentSource.Info.Filepath, noIdentity );
			}
			const FileInfo* known = sourceEntryAt( tree, parentSource.Info.Filepath,
												   mEvents[enclosingDestination].Info.Filepath,
												   destination.Info.Filepath );
			if ( known && known->sameInode( destination.Info ) &&
				 ( known->Permissions & S_IFMT ) == ( destination.Info.Permissions & S_IFMT ) ) {
				continue;
			}
		}

		moves.MoveOf[deleted] = created;
		moves.MoveOf[created] = created;
		moves.SourceOf[created] = deleted;
		hasMove = true;

		if ( source.Info.isDirectory() ) {
			firstArrival = std::min( firstArrival, created );
			movedSources[source.Owner][source.Info.Filepath.substr(
				0, directoryLength( source.Info.Filepath ) )] = created;
			movedDestinations[destination.Owner][destination.Info.Filepath.substr(
				0, directoryLength( destination.Info.Filepath ) )] = created;
			if ( !mSourceTrees.empty() && comparesTrees( deleted, created ) ) {
				if ( comparedTrees.empty() )
					comparedTrees.assign( mEvents.size(), false );
				comparedTrees[created] = true;
				moves.Reconciled.push_back( created );
			}
		}
	}

	// A move whose source is inside a moved directory: when that move is reported first, the
	// listener knows the entry where it put it, wherever the entry went from there. Found once
	// every directory move is known: the pairs go by destination path, and the move enclosing
	// a source can come after it.
	if ( !movedSources.empty() )
		for ( size_t i = 0; i < mEvents.size(); i++ )
			if ( moves.MoveOf[i] == i ) {
				const size_t enclosing = enclosingMove( movedSources, mEvents[moves.SourceOf[i]] );
				if ( Moves::None != enclosing && enclosing != i )
					moves.Within[i] = enclosing;
			}

	// The Deletes and Adds inside the moved directories, by the deepest one, each directory
	// looked up once.
	if ( !movedSources.empty() ) {
		std::map<const Watcher*, NearestDirectory<size_t>> sourceMoves, destinationMoves;
		for ( const auto& owned : movedSources )
			sourceMoves.emplace( owned.first,
								 NearestDirectory<size_t>( owned.second, Moves::None ) );
		for ( const auto& owned : movedDestinations )
			destinationMoves.emplace( owned.first,
									  NearestDirectory<size_t>( owned.second, Moves::None ) );
		// The deepest directory move of the event's registration containing it.
		auto moveOf = []( std::map<const Watcher*, NearestDirectory<size_t>>& moved,
						  const Event& event ) {
			auto owned = moved.find( event.Owner );
			return owned == moved.end() ? Moves::None : owned->second.of( event.Info.Filepath );
		};
		for ( size_t i = 0; i < mEvents.size(); i++ ) {
			// A rescan's change belongs to the arriving tree even when that tree already moved
			// again and cannot be compared yet. Preserve that fact through a hold: looking up
			// its relocated snapshot next pass must not expose only one of its Add/Delete pair.
			if ( i > firstArrival && i >= mPassReleased &&
				 ( Actions::Delete == mEvents[i].ActionType ||
				   Actions::Moved == mEvents[i].ActionType ) ) {
				const size_t arrival = moveOf( destinationMoves, mEvents[i] );
				if ( Moves::None != arrival && arrival < i )
					mEvents[i].ArrivalChange = true;
			}
			if ( Moves::None != moves.MoveOf[i] )
				continue;
			if ( Actions::Delete == mEvents[i].ActionType ) {
				// Not a Delete held from the previous pass inside a directory whose own Delete
				// came in this one: it happened before the directory left, and comes before it.
				size_t move = moveOf( sourceMoves, mEvents[i] );
				if ( Moves::None == move ) {
					move = arrivedInComparedTree( i );
					if ( Moves::None != move )
						mEvents[i].ArrivalChange = true;
				}
				if ( Moves::None == move || i >= mPassReleased ||
					 moves.SourceOf[move] < mPassReleased )
					moves.MoveOf[i] = move;
			} else if ( Actions::Add == mEvents[i].ActionType ) {
				// Not for a move held from the previous pass, compared with the tree it arrived
				// with: what its watch added inside it since follows it.
				const size_t move = moveOf( destinationMoves, mEvents[i] );
				if ( Moves::None == move || move >= mPassReleased || i < mPassReleased )
					moves.MoveOf[i] = move;
			} else if ( Actions::Moved == mEvents[i].ActionType && !comparedTrees.empty() ) {
				// A rename the destination's scan found inside a compared tree: the comparison
				// reports it, from the tree the directory left. Not for a move held from the
				// previous pass, compared with the tree it arrived with: its renames since
				// follow it.
				const size_t move = moveOf( destinationMoves, mEvents[i] );
				if ( Moves::None != move && comparedTrees[move] &&
					 ( move >= mPassReleased ||
					   ( mEvents[i].ArrivalChange && i < mPassReleased ) ) ) {
					moves.MoveOf[i] = move;
					mEvents[i].ArrivalChange = true;
				}
			}
		}
	}
	return hasMove;
}

void FileActionBatch::followEnclosingMoves( Moves& moves ) {
	const size_t count = mEvents.size();
	// The directory moves by the registration of their destination, then by their destination,
	// each with the one of that registration enclosing it.
	std::map<const Watcher*, std::unordered_map<std::string, size_t>> destinations;
	for ( size_t move = 0; move < count; move++ )
		if ( moves.MoveOf[move] == move && mEvents[move].Info.isDirectory() )
			destinations[mEvents[move].Owner][mEvents[move].Info.Filepath.substr(
				0, directoryLength( mEvents[move].Info.Filepath ) )] = move;
	if ( destinations.empty() )
		return;
	std::map<const Watcher*, NearestDirectory<size_t>> nearest;
	for ( const auto& owned : destinations )
		nearest.emplace( owned.first, NearestDirectory<size_t>( owned.second, Moves::None ) );
	auto enclosing = [&nearest]( const Event& event ) {
		auto owned = nearest.find( event.Owner );
		return owned == nearest.end() ? Moves::None : owned->second.of( event.Info.Filepath );
	};
	std::unordered_map<size_t, size_t> outer;
	for ( const auto& owned : destinations )
		for ( const auto& destination : owned.second )
			outer[destination.second] = enclosing( mEvents[destination.second] );

	// For each event, the deepest directory move after it whose destination contains it. That
	// move follows the moves enclosing it the same way, so all of them come first. Deletes
	// refer to what was there before: they are not moved past the directory's arrival.
	std::vector<size_t>& after = mScratch.After;
	after.assign( count, Moves::None );
	bool reorders = false;
	for ( size_t i = 0; i < count; i++ ) {
		if ( mEvents[i].ActionType == Actions::Delete || mEvents[i].Info.Filepath.empty() )
			continue;
		for ( size_t move = enclosing( mEvents[i] ); Moves::None != move;
			  move = outer.at( move ) ) {
			if ( move > i ) {
				after[i] = move;
				reorders = true;
				break;
			}
		}
	}
	if ( !reorders )
		return;

	// Each event that follows a move goes right after it, in collection order, each followed by
	// its own followers. A move is always later than the events that follow it, so this ends.
	// The followers of move m are Followers[FollowerStart[m] .. FollowerStart[m + 1]).
	std::vector<size_t>& start = mScratch.FollowerStart;
	std::vector<size_t>& followers = mScratch.Followers;
	start.assign( count + 1, 0 );
	for ( size_t i = 0; i < count; i++ )
		if ( Moves::None != after[i] )
			start[after[i] + 1]++;
	for ( size_t m = 0; m < count; m++ )
		start[m + 1] += start[m];
	followers.resize( start[count] );
	{
		// Filled in collection order: the next free place of each move's followers.
		std::vector<size_t>& next = mScratch.Position;
		next.assign( start.begin(), start.end() - 1 );
		for ( size_t i = 0; i < count; i++ )
			if ( Moves::None != after[i] )
				followers[next[after[i]]++] = i;
	}
	std::vector<size_t>& order = mScratch.Order;
	order.clear();
	order.reserve( count );
	std::vector<size_t>& stack = mScratch.Stack;
	stack.clear();
	for ( size_t i = 0; i < count; i++ ) {
		if ( Moves::None != after[i] )
			continue;
		stack.push_back( i );
		while ( !stack.empty() ) {
			const size_t next = stack.back();
			stack.pop_back();
			order.push_back( next );
			for ( size_t f = start[next + 1]; f-- > start[next]; )
				stack.push_back( followers[f] );
		}
	}

	std::vector<size_t>& position = mScratch.Position;
	position.resize( count );
	for ( size_t i = 0; i < count; i++ )
		position[order[i]] = i;
	std::vector<size_t>& remapped = mScratch.Remapped;
	auto remap = [&]( std::vector<size_t>& links ) {
		remapped.assign( count, Moves::None );
		for ( size_t i = 0; i < count; i++ )
			if ( Moves::None != links[i] )
				remapped[position[i]] = position[links[i]];
		links.swap( remapped );
	};
	remap( moves.MoveOf );
	remap( moves.SourceOf );
	for ( size_t& move : moves.Reconciled )
		move = position[move];
	std::unordered_map<size_t, size_t> within;
	for ( const auto& move : moves.Within )
		within[position[move.first]] = position[move.second];
	moves.Within.swap( within );
	std::vector<Event>& events = mScratch.Events;
	events.clear();
	events.reserve( count );
	for ( size_t i : order )
		events.push_back( std::move( mEvents[i] ) );
	mEvents.swap( events );
	events.clear();
}

namespace {

/// The kind of an entry, its file type, compared with its identity: an identity reused by an
/// entry of another kind, as a directory created where a deleted file was may reuse its inode, or
/// a socket where a FIFO was, is another entry.
unsigned kindOf( const FileInfo* entry ) {
	return entry->Permissions & S_IFMT;
}

/// An entry of a tree, by identity, pointing into a snapshot or an event.
struct TreeEntry {
	FileIdentity Identity;
	const FileInfo* Info;

	/// Orders the entries by identity, then kind.
	bool before( const TreeEntry& other ) const {
		return Identity < other.Identity ||
			   ( Identity == other.Identity && kindOf( Info ) < kindOf( other.Info ) );
	}

	bool sameEntry( const TreeEntry& other ) const {
		return Identity == other.Identity && kindOf( Info ) == kindOf( other.Info );
	}
};

/// One end of a directory move: the entries of the tree below the directory, by identity and by
/// path. Paths are compared below the root, without copying them.
struct TreeSide {
	size_t RootLength{ 0 };
	std::vector<TreeEntry> ById;
	std::vector<const FileInfo*> ByPath;

	/// @return The path below the root, starting with a separator.
	std::string relative( const FileInfo* entry ) const {
		return entry->Filepath.substr( RootLength );
	}

	/// Sorts the entries by identity and kind, then by path: below the root, as they all share
	/// it.
	void index() {
		std::sort( ById.begin(), ById.end(), []( const TreeEntry& a, const TreeEntry& b ) {
			return a.before( b ) || ( a.sameEntry( b ) && a.Info->Filepath < b.Info->Filepath );
		} );
		ById.erase( std::unique( ById.begin(), ById.end(),
								 []( const TreeEntry& a, const TreeEntry& b ) {
									 return a.Identity == b.Identity &&
											a.Info->Filepath == b.Info->Filepath;
								 } ),
					ById.end() );
	}

	/// Indexes the entries by path, once some differ.
	void indexPaths() {
		ByPath.clear();
		ByPath.reserve( ById.size() );
		for ( const TreeEntry& entry : ById )
			ByPath.push_back( entry.Info );
		const size_t length = RootLength;
		std::sort( ByPath.begin(), ByPath.end(), [length]( const FileInfo* a, const FileInfo* b ) {
			return a->Filepath.compare( length, std::string::npos, b->Filepath, length,
										std::string::npos ) < 0;
		} );
	}

	/// Whether the side has an entry of the same identity and kind. Needs index().
	bool has( const TreeEntry& key ) const {
		auto it = std::lower_bound( ById.begin(), ById.end(), key,
									[]( const TreeEntry& entry, const TreeEntry& value ) {
										return entry.before( value );
									} );
		return it != ById.end() && it->sameEntry( key );
	}

	/// @return The entry at a path below the root, or NULL.
	const FileInfo* atPath( const std::string& relative ) const {
		const size_t length = RootLength;
		auto it = std::lower_bound( ByPath.begin(), ByPath.end(), relative,
									[length]( const FileInfo* entry, const std::string& path ) {
										return entry->Filepath.compare( length, std::string::npos,
																		path ) < 0;
									} );
		return it != ByPath.end() &&
					   0 == ( *it )->Filepath.compare( length, std::string::npos, relative )
				   ? *it
				   : NULL;
	}

	/// @return The directory with the identity, or NULL.
	const FileInfo* directory( const FileIdentity& identity ) const {
		auto it =
			std::lower_bound( ById.begin(), ById.end(), identity,
							  []( const TreeEntry& entry, const FileIdentity& id ) {
								  return entry.Identity < id ||
										 ( entry.Identity == id && kindOf( entry.Info ) < S_IFDIR );
							  } );
		return it != ById.end() && it->Identity == identity && it->Info->isDirectory() ? it->Info
																					   : NULL;
	}
};

/// A name in a path, pointing into it.
struct NameRef {
	const char* Data;
	size_t Size;

	bool operator==( const NameRef& other ) const {
		return Size == other.Size && 0 == std::memcmp( Data, other.Data, Size );
	}
	bool operator!=( const NameRef& other ) const { return !( *this == other ); }
};

NameRef nameOf( const FileInfo* entry ) {
	const size_t slash = entry->Filepath.rfind( FileSystem::getOSSlash() );
	return { entry->Filepath.data() + slash + 1, entry->Filepath.size() - slash - 1 };
}

/// A name in a directory, by the directory's node.
struct Slot {
	int Parent;
	NameRef Name;

	bool operator==( const Slot& other ) const {
		return Parent == other.Parent && Name == other.Name;
	}
};

struct SlotHash {
	size_t operator()( const Slot& slot ) const {
		size_t hash = 14695981039346656037ull ^ static_cast<size_t>( slot.Parent );
		for ( size_t i = 0; i < slot.Name.Size; i++ )
			hash = ( hash ^ static_cast<unsigned char>( slot.Name.Data[i] ) ) * 1099511628211ull;
		return hash;
	}
};

} // namespace

std::string FileActionBatch::TreeChanges::pathFor( const TreeChange& change ) const {
	if ( !change.Path.empty() ) {
		return change.Path;
	}
	return change.ActionType == Actions::Delete
			   ? DestinationRoot + change.Entry->Filepath.substr( SourceLength )
			   : change.Entry->Filepath;
}

std::string FileActionBatch::TreeChanges::oldPathFor( const TreeChange& change ) const {
	return !change.OldPath.empty() || NULL == change.Source
			   ? change.OldPath
			   : DestinationRoot + change.Source->Filepath.substr( SourceLength );
}

// Earlier callbacks describe the listener's source tree more recently than incomplete
// snapshots can. Replay just those touched paths. Parent/name links let a directory rename
// move all known descendants without walking or copying them for every rename.
class FileActionBatch::SourceHistory {
  public:
	ListsByPosition<size_t> Events;

	void resetIndex() {
		mIndexPositions.clear();
		mIndexesUsed = 0;
	}

	const std::vector<const FileInfo*>& index( const FileIdentity& identity,
											   const std::vector<FileInfoList>& lists ) {
		if ( const size_t* known = mIndexPositions.find( identity ) ) {
			return mIndexes[*known];
		}
		const size_t position = mIndexesUsed++;
		if ( position == mIndexes.size() ) {
			mIndexes.emplace_back();
			mIndexCapacity++;
		}
		std::vector<const FileInfo*>& entries = mIndexes[position];
		const size_t capacity = entries.capacity();
		entries.clear();
		for ( const auto& list : lists ) {
			for ( const auto& entry : list ) {
				entries.push_back( &entry );
			}
		}
		std::sort( entries.begin(), entries.end(), []( const FileInfo* a, const FileInfo* b ) {
			return a->Filepath < b->Filepath;
		} );
		mIndexPositions[identity] = position;
		mIndexCapacity += entries.capacity() - capacity;
		// Count the index itself too: many empty snapshots must not retain an unbounded pool.
		mIndexedEntries += entries.size() + 1;
		return entries;
	}

	const FileInfo* entryAt( const std::vector<const FileInfo*>& entries,
							 const std::string& sourceRoot, const std::string& destinationRoot,
							 const std::string& destinationPath ) {
		const size_t rootLength = directoryLength( destinationRoot );
		const size_t end = directoryLength( destinationPath );
		if ( end <= rootLength || destinationPath[rootLength] != FileSystem::getOSSlash() ||
			 destinationPath.compare( 0, rootLength, destinationRoot, 0, rootLength ) != 0 ) {
			return NULL;
		}
		mLookupPath.assign( sourceRoot, 0, directoryLength( sourceRoot ) );
		mLookupPath.append( destinationPath, rootLength, end - rootLength );
		for ( int trailing = 0; trailing < 2; ++trailing ) {
			auto found = std::lower_bound( entries.begin(), entries.end(), mLookupPath,
										   []( const FileInfo* entry, const std::string& path ) {
											   return entry->Filepath < path;
										   } );
			if ( found != entries.end() && ( *found )->Filepath == mLookupPath ) {
				return *found;
			}
			// Native directory metadata may have a final separator. Look up that form
			// separately: prefix siblings such as dir-x sort before dir/ in the index.
			mLookupPath += FileSystem::getOSSlash();
		}
		return NULL;
	}

	void reset( const std::string& root ) {
		clear();
		mRoot = &root;
		if ( root.size() != directoryLength( root ) ) {
			mRootPath.assign( root, 0, directoryLength( root ) );
			mRoot = &mRootPath;
		}
		mNodes.emplace_back();
		mNodes[0].Present = mNodes[0].Ready = mNodes[0].Directory = true;
		mNodes[0].CurrentPath = mRoot;
	}

	void clear() {
		mUsedNodes = std::max( mUsedNodes, mNodes.size() );
		mSlots.clear();
		mNodes.clear();
		mStack.clear();
		mRoot = NULL;
	}

	void endPass() {
		// A deeply nested history may use many nodes with few callbacks, so the batch's
		// event-count retention limit alone does not bound this cache after an idle pass.
		if ( mNodes.capacity() > RetainedEvents && 4 * mUsedNodes < mNodes.capacity() ) {
			std::vector<Node>().swap( mNodes );
			decltype( mSlots )().swap( mSlots );
			std::vector<int>().swap( mStack );
		}
		mUsedNodes = 0;
		if ( mIndexCapacity > RetainedEvents && 4 * mIndexedEntries < mIndexCapacity ) {
			decltype( mIndexes )().swap( mIndexes );
			mIndexPositions = IdentityTable<size_t>();
			mIndexCapacity = 0;
		}
		mIndexedEntries = 0;
		resetIndex();
		Events.reset( 0 );
	}

	void apply( const Event& event ) {
		if ( Actions::Add == event.ActionType ) {
			add( event.Info );
		} else if ( Actions::Delete == event.ActionType ) {
			erase( event.Info.Filepath );
		} else if ( Actions::Moved == event.ActionType ) {
			if ( event.OldFilename.empty() )
				return;
			const std::string from =
				!event.OldFilename.empty() && event.OldFilename[0] == FileSystem::getOSSlash()
					? event.OldFilename
					: FileSystem::pathRemoveFileName( event.Info.Filepath ) + event.OldFilename;
			move( event.Info, from, false );
		}
	}

	/// Unlike an ordinary rename's temporary old path, from belongs to a stable event.
	void applyMove( const FileInfo& info, const std::string& from ) { move( info, from, true ); }

	/// Contents carried by an earlier move, unless a callback already changed that slot.
	void mergeTree( const std::string& from, const std::string& to,
					const std::vector<const FileInfo*>& entries, std::deque<FileInfo>& copies,
					bool sorted = false ) {
		const size_t length = directoryLength( from );
		auto begin = entries.begin();
		if ( sorted ) {
			mLookupPath.assign( from, 0, length );
			mLookupPath += FileSystem::getOSSlash();
			begin = std::lower_bound( begin, entries.end(), mLookupPath,
									  []( const FileInfo* entry, const std::string& path ) {
										  return entry->Filepath < path;
									  } );
		}
		for ( auto current = begin; current != entries.end(); ++current ) {
			const FileInfo* entry = *current;
			if ( entry->Filepath.size() <= length ||
				 entry->Filepath[length] != FileSystem::getOSSlash() ||
				 entry->Filepath.compare( 0, length, from, 0, length ) != 0 ) {
				if ( sorted ) {
					break;
				}
				continue;
			}
			if ( entry->Filepath.size() == length + 1 ) {
				continue;
			}
			mLookupPath.assign( to, 0, directoryLength( to ) );
			mLookupPath.append( entry->Filepath, length, std::string::npos );
			const int node = find( mLookupPath, directoryLength( mLookupPath ), false );
			if ( node == Removed || ( node >= 0 && mNodes[node].Info ) ) {
				continue;
			}
			if ( mLookupPath == entry->Filepath ) {
				add( *entry );
			} else {
				copies.push_back( *entry );
				copies.back().Filepath = mLookupPath;
				add( copies.back() );
			}
		}
	}

	void apply( const TreeChanges& changes, std::deque<FileInfo>& copies ) {
		for ( const TreeChange& change : changes.Changes ) {
			const std::string* from = NULL;
			if ( change.ActionType == Actions::Moved ) {
				copies.emplace_back();
				copies.back().Filepath = changes.oldPathFor( change );
				from = &copies.back().Filepath;
			}
			copies.push_back( *change.Entry );
			copies.back().Filepath = changes.pathFor( change );
			if ( change.ActionType == Actions::Delete ) {
				erase( copies.back().Filepath );
			} else if ( from ) {
				applyMove( copies.back(), *from );
			} else {
				add( copies.back() );
			}
		}
	}

	void collect( const TreeSide& before, const TreeSide& after,
				  std::vector<const FileInfo*>& entries, std::deque<FileInfo>& copies ) {
		entries.clear();
		for ( size_t i = 1; i < mNodes.size(); ++i ) {
			if ( !resolve( static_cast<int>( i ) ) )
				continue;
			Node& node = mNodes[i];
			const std::string& path = *node.CurrentPath;
			std::string relative;
			if ( NULL == node.Info || node.Info->Inode == 0 )
				relative.assign( path, directoryLength( *mRoot ), std::string::npos );
			if ( NULL == node.Info )
				node.Info = before.atPath( relative );
			if ( NULL == node.Info || node.Info->Inode == 0 ) {
				const FileInfo* known = before.atPath( relative );
				if ( !known || !known->Inode || known->isDirectory() != node.Directory )
					known = after.atPath( relative );
				if ( known && known->Inode && known->isDirectory() == node.Directory ) {
					copies.push_back( *known );
				} else if ( node.Info ) {
					copies.push_back( *node.Info );
					copies.back().Permissions = node.Directory ? S_IFDIR : S_IFREG;
				} else {
					copies.emplace_back();
					copies.back().Permissions = S_IFDIR;
				}
				copies.back().Filepath = path;
				node.Info = &copies.back();
			} else if ( node.Info->Filepath != path ) {
				copies.push_back( *node.Info );
				copies.back().Filepath = path;
				node.Info = &copies.back();
			}
			entries.push_back( node.Info );
		}
	}

	bool accepts( const FileInfo& entry ) {
		const int node = find( entry.Filepath, directoryLength( entry.Filepath ), false );
		return node == Missing ||
			   ( node >= 0 && ( !mNodes[node].Info || mNodes[node].Info == &entry ) );
	}

  private:
	static constexpr int Missing = -1;
	static constexpr int Removed = -2;
	struct Node {
		const FileInfo* Info{ NULL };
		const std::string* CurrentPath{ NULL };
		NameRef Name{ NULL, 0 };
		std::string Path;
		int Parent{ -1 };
		bool Present{ true };
		bool Ready{ false };
		bool Reachable{ false };
		bool Directory{ true };
	};
	std::vector<Node> mNodes;
	std::unordered_map<Slot, int, SlotHash> mSlots;
	std::vector<int> mStack;
	const std::string* mRoot{ NULL };
	std::string mRootPath;
	size_t mUsedNodes{ 0 };
	IdentityTable<size_t> mIndexPositions;
	std::vector<std::vector<const FileInfo*>> mIndexes;
	size_t mIndexesUsed{ 0 };
	size_t mIndexedEntries{ 0 };
	size_t mIndexCapacity{ 0 };
	std::string mLookupPath;

	bool contains( const std::string& path ) const {
		const size_t length = directoryLength( *mRoot );
		return directoryLength( path ) > length && path[length] == FileSystem::getOSSlash() &&
			   path.compare( 0, length, *mRoot, 0, length ) == 0;
	}

	void move( const FileInfo& info, const std::string& from, bool stableSource ) {
		const int node = find( from, directoryLength( from ), false );
		if ( node <= 0 ) {
			if ( stableSource ) {
				erase( from );
			}
			add( info );
			return;
		}
		const Slot old{ mNodes[node].Parent, mNodes[node].Name };
		mSlots.find( old )->second = Removed;
		mNodes[node].Present = false;
		if ( contains( info.Filepath ) ) {
			place( node, info );
		}
	}

	int find( const std::string& path, size_t end, bool create ) {
		const size_t rootLength = directoryLength( *mRoot );
		if ( end == rootLength && path.compare( 0, end, *mRoot, 0, end ) == 0 )
			return 0;
		if ( !contains( path ) )
			return Missing;
		int parent = 0;
		for ( size_t begin = rootLength + 1; begin < end; ) {
			if ( parent > 0 && !mNodes[parent].Directory )
				return Removed;
			size_t next = path.find( FileSystem::getOSSlash(), begin );
			if ( next == std::string::npos || next > end )
				next = end;
			const Slot slot{ parent, { path.data() + begin, next - begin } };
			auto found = mSlots.find( slot );
			if ( found == mSlots.end() || found->second == Removed ) {
				if ( !create )
					return found == mSlots.end() ? Missing : Removed;
				const int node = static_cast<int>( mNodes.size() );
				mNodes.emplace_back();
				mNodes[node].Parent = parent;
				mNodes[node].Name = slot.Name;
				mSlots[slot] = node;
				parent = node;
			} else {
				parent = found->second;
			}
			begin = next + 1;
		}
		return parent;
	}

	void place( int node, const FileInfo& info ) {
		const size_t end = directoryLength( info.Filepath );
		const size_t slash = info.Filepath.rfind( FileSystem::getOSSlash(), end - 1 );
		const int parent = find( info.Filepath, slash, true );
		if ( parent < 0 ) {
			mNodes[node].Present = false;
			return;
		}
		const Slot slot{ parent, { info.Filepath.data() + slash + 1, end - slash - 1 } };
		auto existing = mSlots.find( slot );
		if ( existing != mSlots.end() && existing->second >= 0 && existing->second != node )
			mNodes[existing->second].Present = false;
		Node& entry = mNodes[node];
		entry.Parent = parent;
		entry.Name = slot.Name;
		entry.Info = &info;
		entry.Directory = info.isDirectory() || FileSystem::slashAtEnd( info.Filepath );
		entry.Present = true;
		mSlots[slot] = node;
	}

	void add( const FileInfo& info ) {
		if ( !contains( info.Filepath ) )
			return;
		int node = find( info.Filepath, directoryLength( info.Filepath ), false );
		if ( node < 0 || ( mNodes[node].Info && !mNodes[node].Info->sameInode( info ) ) ) {
			node = static_cast<int>( mNodes.size() );
			mNodes.emplace_back();
		}
		place( node, info );
	}

	void erase( const std::string& path ) {
		if ( !contains( path ) )
			return;
		const size_t end = directoryLength( path );
		const size_t slash = path.rfind( FileSystem::getOSSlash(), end - 1 );
		// Below a directory erased already, as the generic backend reports a directory's Delete
		// before those inside it: gone with it. Creating the parent would bring it back, as a
		// directory the comparison then reports deleted again.
		if ( Removed == find( path, slash, false ) )
			return;
		const int parent = find( path, slash, true );
		if ( parent < 0 )
			return;
		const Slot slot{ parent, { path.data() + slash + 1, end - slash - 1 } };
		auto existing = mSlots.find( slot );
		if ( existing != mSlots.end() && existing->second >= 0 )
			mNodes[existing->second].Present = false;
		mSlots[slot] = Removed;
	}

	bool resolve( int node ) {
		mStack.clear();
		int parent = node;
		while ( parent > 0 && !mNodes[parent].Ready && mStack.size() < mNodes.size() ) {
			mStack.push_back( parent );
			parent = mNodes[parent].Parent;
		}
		bool reachable = parent == 0 || ( parent > 0 && mNodes[parent].Reachable );
		if ( mStack.size() == mNodes.size() )
			reachable = false;
		for ( auto it = mStack.rbegin(); it != mStack.rend(); ++it ) {
			Node& entry = mNodes[*it];
			reachable = reachable && entry.Present;
			entry.Ready = true;
			entry.Reachable = reachable;
			if ( !reachable )
				continue;
			const std::string& prefix = *mNodes[entry.Parent].CurrentPath;
			if ( entry.Info && entry.Info->Filepath.size() == prefix.size() + 1 + entry.Name.Size &&
				 entry.Info->Filepath.compare( 0, prefix.size(), prefix ) == 0 &&
				 entry.Info->Filepath.compare( prefix.size() + 1, entry.Name.Size, entry.Name.Data,
											   entry.Name.Size ) == 0 ) {
				entry.CurrentPath = &entry.Info->Filepath;
			} else {
				entry.Path = prefix + FileSystem::getOSSlash();
				entry.Path.append( entry.Name.Data, entry.Name.Size );
				entry.CurrentPath = &entry.Path;
			}
		}
		return mNodes[node].Reachable;
	}
};

FileActionBatch::Scratch::Scratch() = default;
FileActionBatch::Scratch::~Scratch() = default;
FileActionBatch::Scratch::Scratch( Scratch&& ) = default;
FileActionBatch::Scratch& FileActionBatch::Scratch::operator=( Scratch&& ) = default;

const std::vector<const FileInfo*>*
FileActionBatch::indexedSourceTree( const FileIdentity& identity ) {
	auto tree = mSourceTrees.find( identity );
	if ( tree == mSourceTrees.end() ) {
		return NULL;
	}
	if ( !mScratch.PriorSource ) {
		mScratch.PriorSource.reset( new SourceHistory );
	}
	return &mScratch.PriorSource->index( identity, tree->second );
}

const FileInfo* FileActionBatch::sourceEntryAt( const FileIdentity& identity,
												const std::string& sourceRoot,
												const std::string& destinationRoot,
												const std::string& destinationPath ) {
	const std::vector<const FileInfo*>* entries = indexedSourceTree( identity );
	return entries ? mScratch.PriorSource->entryAt( *entries, sourceRoot, destinationRoot,
													destinationPath )
				   : NULL;
}

void FileActionBatch::resetSourceIndex() {
	if ( mScratch.PriorSource ) {
		mScratch.PriorSource->resetIndex();
	}
}

/// Orders the changes that turn the tree before a directory move, as its Moved event leaves it
/// at the destination, into the tree the destination found, so that a listener can apply them
/// one after the other: each Delete, Add and Moved event names an existing entry, or a free name
/// in an existing directory. It works on the changed entries and their ancestors only: an entry
/// is changed unless its parent and name are the same at both ends, by identity, not by path.
/// Names point into the entries' paths, which outlive it.
class FileActionBatch::TreePlanner {
  public:
	TreePlanner( const TreeSide& before, const TreeSide& after, TreeChanges& output ) :
		mBefore( before ), mAfter( after ), mOutput( output ) {
		mNodes.emplace_back();
		mNodes[0].Present = true;
		mNodes[0].Directory = true;
	}

	/// Adds an entry that may have changed: at either end, or at both.
	void consider( const FileInfo* before, const FileInfo* after ) {
		const FileInfo* entry = before ? before : after;
		if ( entry->isDirectory() )
			directoryNode( entry, before != NULL );
		else
			fileNode( before, after );
	}

	/// @return False when the changes cannot be ordered: directories that wait for one another.
	bool plan();

  private:
	struct Node {
		const FileInfo* Before{ NULL };
		const FileInfo* After{ NULL };
		int BeforeParent{ -1 };
		int AfterParent{ -1 };
		/// In the tree being turned: its parent, whether its name is the one after, whether it
		/// is there, and how many changed entries it holds.
		int Parent{ -1 };
		int Children{ 0 };
		bool AtAfter{ false };
		bool Present{ false };
		bool Directory{ false };
		bool Changed{ false };
		/// Reported as deleted, to be created again: a move that waits in a cycle.
		bool Recreate{ false };
		bool Done{ false };
		bool Queued{ false };
	};

	const TreeSide& mBefore;
	const TreeSide& mAfter;
	TreeChanges& mOutput;
	std::vector<Node> mNodes;
	std::unordered_map<FileIdentity, int, FileIdentityHash> mDirectories;
	/// A reported directory whose identity could not be read is distinct at each path.
	std::unordered_map<const FileInfo*, int> mUnknownDirectories;
	std::unordered_map<Slot, int, SlotHash> mOccupied;
	std::unordered_map<Slot, std::vector<int>, SlotHash> mSlotWaiters;
	std::unordered_map<int, std::vector<int>> mNodeWaiters;
	std::deque<int> mQueue;
	/// The changes not run yet.
	size_t mRemaining{ 0 };
	bool mFailed{ false };

	NameRef name( int index ) const {
		const Node& node = mNodes[index];
		return nameOf( node.AtAfter ? node.After : node.Before );
	}

	int parentNode( const TreeSide& side, const FileInfo* entry ) {
		const std::string relative = side.relative( entry );
		const size_t slash = relative.rfind( FileSystem::getOSSlash() );
		if ( 0 == slash )
			return 0;
		const FileInfo* parent = side.atPath( relative.substr( 0, slash ) );
		if ( NULL == parent || !parent->isDirectory() ) {
			mFailed = true;
			return 0;
		}
		return directoryNode( parent, &side == &mBefore );
	}

	int directoryNode( const FileInfo* entry, bool before ) {
		if ( entry->Inode != 0 ) {
			// A tree can list a directory twice, from snapshots taken at different moments: the
			// node is the one entry its side keeps, any other listing is an entry of its own.
			const int index = directoryNode( entry->identity() );
			const FileInfo* kept = before ? mNodes[index].Before : mNodes[index].After;
			if ( NULL == kept || kept == entry )
				return index;
		}
		auto found = mUnknownDirectories.find( entry );
		if ( found != mUnknownDirectories.end() )
			return found->second;
		const int index = static_cast<int>( mNodes.size() );
		mUnknownDirectories[entry] = index;
		mNodes.emplace_back();
		mNodes[index].Directory = true;
		( before ? mNodes[index].Before : mNodes[index].After ) = entry;
		resolve( index );
		return index;
	}

	void resolve( int index ) {
		if ( mNodes[index].Before ) {
			const int parent = parentNode( mBefore, mNodes[index].Before );
			mNodes[index].BeforeParent = parent;
		}
		if ( mNodes[index].After ) {
			const int parent = parentNode( mAfter, mNodes[index].After );
			mNodes[index].AfterParent = parent;
		}
	}

	int directoryNode( const FileIdentity& identity ) {
		auto found = mDirectories.find( identity );
		if ( found != mDirectories.end() )
			return found->second;
		const int index = static_cast<int>( mNodes.size() );
		mDirectories[identity] = index;
		mNodes.emplace_back();
		mNodes[index].Directory = true;
		mNodes[index].Before = mBefore.directory( identity );
		mNodes[index].After = mAfter.directory( identity );
		resolve( index );
		return index;
	}

	void fileNode( const FileInfo* before, const FileInfo* after ) {
		const int index = static_cast<int>( mNodes.size() );
		mNodes.emplace_back();
		mNodes[index].Before = before;
		mNodes[index].After = after;
		resolve( index );
	}

	/// @return The node's path below the root, in the tree being turned.
	std::string path( int index ) const {
		std::vector<int> chain;
		for ( int node = index; node > 0; node = mNodes[node].Parent )
			chain.push_back( node );
		std::string result;
		for ( auto node = chain.rbegin(); node != chain.rend(); ++node ) {
			const NameRef part = name( *node );
			result += FileSystem::getOSSlash();
			result.append( part.Data, part.Size );
		}
		return result;
	}

	/// @return The absolute path to report, or nothing when the entry's own path below its
	/// root gives it.
	std::string absolute( const std::string& relative, const TreeSide& side,
						  const FileInfo* entry ) const {
		return 0 == entry->Filepath.compare( side.RootLength, std::string::npos, relative )
				   ? std::string()
				   : mOutput.DestinationRoot + relative;
	}

	void report( Action action, int index, const std::string& oldPath = std::string() ) {
		const Node& node = mNodes[index];
		const std::string now = path( index );
		if ( Actions::Delete == action ) {
			mOutput.Changes.push_back( { action, node.Before, NULL,
										 absolute( now, mBefore, node.Before ), "", Moves::None,
										 Moves::None } );
		} else if ( Actions::Moved == action ) {
			mOutput.Changes.push_back(
				{ action, node.After, node.Before, absolute( now, mAfter, node.After ),
				  absolute( oldPath, mBefore, node.Before ), Moves::None, Moves::None } );
		} else {
			mOutput.Changes.push_back( { action, node.After, NULL,
										 absolute( now, mAfter, node.After ), "", Moves::None,
										 Moves::None } );
		}
	}

	void enqueue( int index ) {
		if ( !mNodes[index].Queued && !mNodes[index].Done ) {
			mNodes[index].Queued = true;
			mQueue.push_back( index );
		}
	}

	void wake( std::vector<int>& waiters ) {
		std::vector<int> woken;
		woken.swap( waiters );
		for ( int index : woken )
			enqueue( index );
	}

	void wakeNode( int index ) {
		auto waiters = mNodeWaiters.find( index );
		if ( waiters != mNodeWaiters.end() )
			wake( waiters->second );
	}

	void place( int index, int parent, bool atAfter ) {
		Node& node = mNodes[index];
		node.Parent = parent;
		node.AtAfter = atAfter;
		node.Present = true;
		mOccupied[{ parent, name( index ) }] = index;
		mNodes[parent].Children++;
		wakeNode( parent );
		wakeNode( index );
	}

	void take( int index ) {
		const Slot slot{ mNodes[index].Parent, name( index ) };
		mOccupied.erase( slot );
		auto waiters = mSlotWaiters.find( slot );
		if ( waiters != mSlotWaiters.end() )
			wake( waiters->second );
		mNodes[slot.Parent].Children--;
		wakeNode( slot.Parent );
		mNodes[index].Present = false;
		wakeNode( index );
	}

	/// @return The entry below index on the way to node, when node is inside index's tree; else
	/// -1.
	int insideOf( int node, int index ) const {
		for ( int child = -1; node >= 0; child = node, node = mNodes[node].Parent )
			if ( node == index )
				return child < 0 ? index : child;
		return -1;
	}

	/// Runs the node's change when it can be applied now, or waits for what it needs.
	void run( int index );
};

void FileActionBatch::TreePlanner::run( int index ) {
	Node& node = mNodes[index];
	node.Queued = false;
	if ( node.Done )
		return;
	if ( node.Before && !node.After ) {
		// Entries that remain must move out first.
		if ( node.Children > 0 ) {
			mNodeWaiters[index].push_back( index );
			return;
		}
		report( Actions::Delete, index );
		take( index );
		mNodes[index].Done = true;
		mRemaining--;
		return;
	}
	const int parent = node.AfterParent;
	if ( !mNodes[parent].Present ) {
		mNodeWaiters[parent].push_back( index );
		return;
	}
	const Slot slot{ parent, nameOf( node.After ) };
	auto occupant = mOccupied.find( slot );
	if ( occupant != mOccupied.end() && occupant->second != index ) {
		mSlotWaiters[slot].push_back( index );
		return;
	}
	if ( node.Present && !node.Recreate ) {
		// A directory cannot move into its own tree: the entry that holds the destination must
		// move out first.
		const int holder = insideOf( parent, index );
		if ( holder >= 0 ) {
			mNodeWaiters[holder].push_back( index );
			return;
		}
		const std::string oldPath = path( index );
		take( index );
		place( index, parent, true );
		report( Actions::Moved, index, oldPath );
	} else {
		place( index, parent, true );
		report( Actions::Add, index );
	}
	mNodes[index].Done = true;
	mRemaining--;
}

bool FileActionBatch::TreePlanner::plan() {
	if ( mFailed )
		return false;
	// The tree before, with the changed entries indexed by their place.
	std::vector<int> deletions, arrivals;
	for ( size_t i = 1; i < mNodes.size(); i++ ) {
		Node& node = mNodes[i];
		node.Changed = !node.Before || !node.After || node.BeforeParent != node.AfterParent ||
					   nameOf( node.Before ) != nameOf( node.After );
		if ( node.Before ) {
			node.Present = true;
			node.Parent = node.BeforeParent;
		}
	}
	for ( size_t i = 1; i < mNodes.size(); i++ ) {
		Node& node = mNodes[i];
		if ( !node.Changed ) {
			node.Done = true;
			continue;
		}
		if ( node.Present ) {
			mOccupied[{ node.Parent, name( static_cast<int>( i ) ) }] = static_cast<int>( i );
			mNodes[node.Parent].Children++;
		}
		( node.After ? arrivals : deletions ).push_back( static_cast<int>( i ) );
	}
	// Deletions first, each before its parent, then arrivals, parents first: the natural order,
	// which the dependencies change where they must.
	auto pathOrder = []( const TreeSide& side, const FileInfo* a, const FileInfo* b ) {
		return a->Filepath.compare( side.RootLength, std::string::npos, b->Filepath,
									side.RootLength, std::string::npos ) < 0;
	};
	std::sort( deletions.begin(), deletions.end(), [&]( int a, int b ) {
		return pathOrder( mBefore, mNodes[b].Before, mNodes[a].Before );
	} );
	std::sort( arrivals.begin(), arrivals.end(), [&]( int a, int b ) {
		return pathOrder( mAfter, mNodes[a].After, mNodes[b].After );
	} );
	for ( int index : deletions )
		enqueue( index );
	for ( int index : arrivals )
		enqueue( index );
	mRemaining = deletions.size() + arrivals.size();
	// The next arrival that may be recreated to break a cycle: one stops being a candidate once
	// done or recreated, and none becomes one, so each is looked at once.
	size_t candidate = 0;

	for ( ;; ) {
		while ( !mQueue.empty() ) {
			const int index = mQueue.front();
			mQueue.pop_front();
			run( index );
		}
		// Whatever is left waits in a cycle, as files swapped do. A file is reported as deleted
		// and created again, which breaks it. Directories that wait for one another are not.
		if ( 0 == mRemaining )
			return true;
		while ( candidate < arrivals.size() ) {
			const Node& node = mNodes[arrivals[candidate]];
			if ( !node.Done && !node.Directory && node.Present && !node.Recreate )
				break;
			candidate++;
		}
		if ( candidate == arrivals.size() )
			return false;
		const int recreated = arrivals[candidate];
		report( Actions::Delete, recreated );
		take( recreated );
		mNodes[recreated].Recreate = true;
		enqueue( recreated );
	}
}

void FileActionBatch::reconcileTrees( Moves& moves ) {
	if ( moves.Reconciled.empty() )
		return;
	const std::unordered_map<std::string, FileIdentity> roots = evidenceRoots();
	// The entries that are halves of moves of their own, by the registration of each half: a
	// registration's tree is compared without its own moves only, as nested registrations each
	// report a move of their own. An identity may have passed through another registration
	// before reaching a tree's snapshot: only the paths actually reported by its own move are
	// excluded from the comparison.
	typedef std::unordered_map<FileIdentity, size_t, FileIdentityHash> OwnMoves;
	std::map<const Watcher*, OwnMoves> movedFrom, movedInto;
	for ( size_t i = 0; i < mEvents.size(); i++ )
		if ( moves.MoveOf[i] == i ) {
			movedInto[mEvents[i].Owner].emplace( mEvents[i].Info.identity(), i );
			movedFrom[mEvents[moves.SourceOf[i]].Owner].emplace( mEvents[i].Info.identity(), i );
		}
	// The moves of their own that leave a compared tree, and those that enter one, by the tree's
	// move. An entry that left is deleted from its tree, unless its move was reported while the
	// directory was still at its source; what moved with it leaves the tree, and what moved with
	// one that entered is reported by its move.
	// The compared trees' roots, by the registration of each end: nested registrations each
	// compare a tree of their own at the same path.
	typedef std::unordered_map<std::string, size_t> Roots;
	std::map<const Watcher*, Roots> sourceRoots, destinationRoots;
	const Roots noRoots;
	auto rootsOf = [&]( const std::map<const Watcher*, Roots>& roots,
						const Watcher* owner ) -> const Roots& {
		auto found = roots.find( owner );
		return found == roots.end() ? noRoots : found->second;
	};
	size_t lastComparedMove = 0;
	for ( size_t move : moves.Reconciled ) {
		const std::string& source = mEvents[moves.SourceOf[move]].Info.Filepath;
		const std::string& destination = mEvents[move].Info.Filepath;
		sourceRoots[mEvents[moves.SourceOf[move]].Owner]
				   [source.substr( 0, directoryLength( source ) )] = move;
		destinationRoots[mEvents[move].Owner]
						[destination.substr( 0, directoryLength( destination ) )] = move;
		lastComparedMove = std::max( lastComparedMove, moves.SourceOf[move] );
	}
	// Most comparisons have no earlier source arrival. Do not allocate history storage or
	// rebuild source state for those passes. Index relevant callbacks once, not per tree.
	// Source order matters even when the destination was scanned first: stop at the last
	// departure, not the last arrival. Later events must not pay path lookups.
	SourceHistory* history = NULL;
	std::vector<size_t>& arrivedBefore = mScratch.Remapped;
	arrivedBefore.clear();
	for ( size_t i = 0; i < lastComparedMove; ++i ) {
		const Event& event = mEvents[i];
		if ( ( moves.MoveOf[i] != Moves::None && moves.MoveOf[i] != i ) || event.Canceled ||
			 event.Superseded ||
			 ( event.ActionType != Actions::Add && event.ActionType != Actions::Moved ) )
			continue;
		const size_t source =
			enclosingRoot( rootsOf( sourceRoots, event.Owner ), event.Info.Filepath, Moves::None );
		if ( source != Moves::None && i < moves.SourceOf[source] &&
			 event.Owner == mEvents[moves.SourceOf[source]].Owner ) {
			if ( !mScratch.PriorSource )
				mScratch.PriorSource.reset( new SourceHistory );
			history = mScratch.PriorSource.get();
			history->Events.reset( mEvents.size() );
			break;
		}
	}
	if ( history ) {
		std::map<const Watcher*, NearestDirectory<size_t>> nearest;
		auto sourceTreeOf = [&]( const Watcher* owner, const std::string& path ) {
			auto found = nearest.find( owner );
			if ( found == nearest.end() )
				found = nearest
							.emplace( owner, NearestDirectory<size_t>( rootsOf( sourceRoots, owner ),
																	   Moves::None ) )
							.first;
			return found->second.of( path );
		};
		// Reuse delivery scratch to select only trees with an earlier arrival or rename.
		// The memoized lookup is shared with the indexing pass below.
		std::vector<bool>& priorSources = mScratch.Converted;
		priorSources.assign( mEvents.size(), false );
		for ( size_t i = 0; i < lastComparedMove; ++i ) {
			const Event& event = mEvents[i];
			if ( ( moves.MoveOf[i] != Moves::None && moves.MoveOf[i] != i ) || event.Canceled ||
				 event.Superseded ||
				 ( event.ActionType != Actions::Add && event.ActionType != Actions::Moved ) )
				continue;
			const size_t source = sourceTreeOf( event.Owner, event.Info.Filepath );
			if ( source != Moves::None && i < moves.SourceOf[source] &&
				 event.Owner == mEvents[moves.SourceOf[source]].Owner )
				priorSources[source] = true;
		}
		for ( size_t i = 0; i < lastComparedMove; ++i ) {
			const Event& event = mEvents[i];
			const size_t claimed = moves.MoveOf[i];
			if ( event.ActionType == Actions::Delete && claimed != Moves::None &&
				 priorSources[claimed] && i < moves.SourceOf[claimed] &&
				 event.Owner == mEvents[moves.SourceOf[claimed]].Owner ) {
				// A source change collected before the parent's own departure must precede
				// later source Adds too. Do not hide that Delete in the parent's comparison.
				moves.MoveOf[i] = Moves::None;
			}
			if ( ( moves.MoveOf[i] != Moves::None && moves.MoveOf[i] != i ) || event.Canceled ||
				 event.Superseded ||
				 ( event.ActionType != Actions::Add && event.ActionType != Actions::Delete &&
				   event.ActionType != Actions::Moved ) )
				continue;
			auto index = [&]( const std::string& path, Watcher* owner, size_t already ) {
				const size_t source = sourceTreeOf( owner, path );
				if ( source != already && source != Moves::None && priorSources[source] &&
					 i < moves.SourceOf[source] &&
					 owner == mEvents[moves.SourceOf[source]].Owner ) {
					history->Events.append( source, i );
					return source;
				}
				return Moves::None;
			};
			const size_t at = index( event.Info.Filepath, event.Owner, Moves::None );
			if ( moves.MoveOf[i] == i ) {
				if ( at != Moves::None ) {
					if ( arrivedBefore.empty() ) {
						arrivedBefore.assign( mEvents.size(), Moves::None );
					}
					arrivedBefore[i] = at;
				}
				const Event& source = mEvents[moves.SourceOf[i]];
				index( source.Info.Filepath, source.Owner, at );
			} else if ( event.ActionType == Actions::Moved && !event.OldFilename.empty() ) {
				const std::string from =
					event.OldFilename[0] == FileSystem::getOSSlash()
						? event.OldFilename
						: FileSystem::pathRemoveFileName( event.Info.Filepath ) + event.OldFilename;
				index( from, event.Owner, at );
			}
		}
		// The changes reported by a child move are part of the source state seen by a
		// later parent move. Plan those child comparisons first, in dependency order.
		priorSources.assign( mEvents.size(), false );
		for ( size_t move : moves.Reconciled ) {
			priorSources[move] = true;
		}
		bool hasDependencies = false;
		std::vector<size_t>& remaining = mScratch.After;
		ListsByPosition<size_t>& parents = mScratch.Skipped;
		for ( size_t move : moves.Reconciled ) {
			history->Events.forEach( move, [&]( size_t child ) {
				if ( arrivedBefore.empty() || arrivedBefore[child] != move ||
					 !priorSources[child] ) {
					return;
				}
				if ( !hasDependencies ) {
					remaining.assign( mEvents.size(), 0 );
					parents.reset( mEvents.size() );
					hasDependencies = true;
				}
				remaining[move]++;
				parents.append( child, move );
			} );
		}
		if ( hasDependencies ) {
			std::vector<size_t>& ready = mScratch.Stack;
			std::vector<size_t>& order = mScratch.Order;
			ready.clear();
			order.clear();
			for ( size_t move : moves.Reconciled ) {
				if ( remaining[move] == 0 ) {
					ready.push_back( move );
				}
			}
			for ( size_t next = 0; next < ready.size(); ++next ) {
				const size_t move = ready[next];
				order.push_back( move );
				parents.forEach( move, [&]( size_t parent ) {
					if ( --remaining[parent] == 0 ) {
						ready.push_back( parent );
					}
				} );
			}
			// Cyclic source histories are broken conservatively during delivery. Keep
			// their original planning order; no uncomputed child's changes are imported.
			for ( size_t move : moves.Reconciled ) {
				if ( remaining[move] != 0 ) {
					order.push_back( move );
				}
			}
			moves.Reconciled.assign( order.begin(), order.end() );
		}
	}
	// The tree whose root contains the path, if any.
	auto treeOf = [&]( const std::map<const Watcher*, Roots>& roots, const Watcher* owner,
					   const std::string& path ) {
		return enclosingRoot( rootsOf( roots, owner ), path, Moves::None );
	};
	// The held Deletes inside a compared tree's source, and the held Adds inside its destination:
	// halves of moves held to the next pass. The comparison counts them as deleted and created,
	// and supersedes them.
	std::unordered_map<size_t, std::vector<size_t>> heldDeletes, heldAdds;
	for ( size_t h = 0; h < mHeld.size(); h++ ) {
		const Event& held = mHeld[h];
		if ( held.Info.Inode == 0 )
			continue;
		if ( Actions::Delete == held.ActionType ) {
			const size_t tree = treeOf( sourceRoots, held.Owner, held.Info.Filepath );
			if ( Moves::None != tree )
				heldDeletes[tree].push_back( h );
		} else if ( Actions::Add == held.ActionType && !held.Canceled ) {
			const size_t tree = treeOf( destinationRoots, held.Owner, held.Info.Filepath );
			if ( Moves::None != tree )
				heldAdds[tree].push_back( h );
		}
	}
	// The directories added without a Delete to pair them, as kqueue reports a directory that
	// arrived from a tree whose entries it did not report: when one left a compared tree, it is
	// delivered with what it holds.
	std::vector<Event*> unpairedDirectories;
	for ( size_t i = 0; i < mEvents.size(); i++ )
		if ( Actions::Add == mEvents[i].ActionType && Moves::None == moves.MoveOf[i] &&
			 mEvents[i].Info.Inode != 0 && mEvents[i].Info.isDirectory() )
			unpairedDirectories.push_back( &mEvents[i] );
	// Held to the next pass, where it may still pair.
	for ( Event& held : mHeld )
		if ( Actions::Add == held.ActionType && !held.Canceled && held.Info.Inode != 0 &&
			 held.Info.isDirectory() )
			unpairedDirectories.push_back( &held );
	std::unordered_map<size_t, std::vector<size_t>> leaving, entering;
	for ( size_t i = 0; i < mEvents.size(); i++ ) {
		if ( moves.MoveOf[i] != i )
			continue;
		const Event& source = mEvents[moves.SourceOf[i]];
		size_t left = treeOf( sourceRoots, source.Owner, source.Info.Filepath );
		// A destination rescan may discover the departure at the tree's arriving path, not
		// the path it left. Its subtree still leaves the enclosing comparison as a whole.
		if ( Moves::None == left ) {
			const size_t arrived = treeOf( destinationRoots, source.Owner, source.Info.Filepath );
			if ( Moves::None != arrived )
				left = arrived;
		}
		if ( Moves::None != left && left != i )
			leaving[left].push_back( i );
		const size_t entered = treeOf( destinationRoots, mEvents[i].Owner, mEvents[i].Info.Filepath );
		if ( Moves::None != entered && entered != i )
			entering[entered].push_back( i );
	}
	// The Deletes each compared move claimed, found once.
	std::unordered_map<size_t, std::vector<size_t>> claimed;
	{
		std::vector<bool>& compared = mScratch.Converted;
		compared.assign( mEvents.size(), false );
		for ( size_t move : moves.Reconciled ) {
			compared[move] = true;
		}
		for ( size_t i = 0; i < arrivedBefore.size(); ++i ) {
			if ( arrivedBefore[i] != Moves::None && mEvents[i].Info.isDirectory() ) {
				compared[i] = true;
			}
		}
		for ( size_t i = 0; i < mEvents.size(); i++ ) {
			const size_t move = moves.MoveOf[i];
			if ( mEvents[i].ActionType == Actions::Delete && Moves::None != move &&
				 compared[move] && i != moves.SourceOf[move] )
				claimed[move].push_back( i );
		}
	}

	for ( size_t move : moves.Reconciled ) {
		const Event& destination = mEvents[move];
		const Event& source = mEvents[moves.SourceOf[move]];
		// The evidence of the directory's own tree, or of the tree it left, of which the part
		// below it is the evidence of its own.
		auto tree = mSourceTrees.find( source.Info.identity() );
		const bool ownTree = tree != mSourceTrees.end();
		if ( !ownTree ) {
			const FileIdentity enclosing =
				enclosingRoot( roots, source.Info.Filepath, FileIdentity( 0, 0 ) );
			tree = mSourceTrees.find( enclosing );
		}
		std::vector<const FileInfo*> destinationTree;
		if ( tree == mSourceTrees.end() || !this->destinationTree( move, destinationTree ) )
			continue;

		const std::string& sourceRoot = source.Info.Filepath;
		const std::string& destinationRoot = destination.Info.Filepath;
		// The move of its own of an entry of this tree: one of the registration the tree arrived
		// in, or of the one it left.
		const OwnMoves* ownInto = NULL;
		const OwnMoves* ownFrom = NULL;
		{
			auto found = movedInto.find( destination.Owner );
			if ( found != movedInto.end() )
				ownInto = &found->second;
			found = movedFrom.find( source.Owner );
			if ( found != movedFrom.end() )
				ownFrom = &found->second;
		}
		auto ownMove = [&]( const FileInfo& entry ) {
			for ( const OwnMoves* own : { ownInto, ownFrom } ) {
				if ( !own )
					continue;
				auto found = own->find( entry.identity() );
				if ( found != own->end() )
					return found->second;
			}
			return Moves::None;
		};
		TreeSide before, after;
		before.RootLength = directoryLength( sourceRoot );
		after.RootLength = directoryLength( destinationRoot );
		auto inside = []( const FileInfo& entry, const std::string& root, size_t length ) {
			return entry.Filepath.size() > length + 1 &&
				   entry.Filepath[length] == FileSystem::getOSSlash() &&
				   entry.Filepath.compare( 0, length, root, 0, length ) == 0;
		};
		auto reportedSeparately = [&]( const FileInfo& entry, size_t rootLength,
									   const std::string& otherRoot, size_t otherLength ) {
			const size_t own = ownMove( entry );
			if ( Moves::None == own || entry.isDirectory() != mEvents[own].Info.isDirectory() )
				return false;
			if ( !arrivedBefore.empty() && arrivedBefore[own] == move ) {
				// Already delivered into this source: the parent carries it, and its own
				// contents remain part of the parent's comparison at both ends.
				return false;
			}
			const size_t length = directoryLength( entry.Filepath );
			auto matches = [&]( const std::string& path ) {
				const size_t end = directoryLength( path );
				if ( length == end && entry.Filepath.compare( 0, length, path, 0, end ) == 0 )
					return true;
				// The enclosing directory's move carries an endpoint from its old root to its
				// new one. Compare below those roots too, without building rebased paths.
				return end > otherLength && path[otherLength] == FileSystem::getOSSlash() &&
					   path.compare( 0, otherLength, otherRoot, 0, otherLength ) == 0 &&
					   length - rootLength == end - otherLength &&
					   entry.Filepath.compare( rootLength, length - rootLength, path, otherLength,
											   end - otherLength ) == 0;
			};
			return matches( mEvents[own].Info.Filepath ) ||
				   matches( mEvents[moves.SourceOf[own]].Info.Filepath );
		};
		// The entries still in the destination's tree where this move put them, that leave it on
		// moves of their own: the destination's watch has not reported them gone, and will on a
		// later scan. Compared where they are, their moves are Adds where they went: a Delete now
		// and the watch's later would report them gone twice.
		std::unordered_set<size_t>& staying = mScratch.Staying;
		staying.clear();
		for ( const FileInfo* entry : destinationTree ) {
			if ( entry->Inode == 0 || !inside( *entry, destinationRoot, after.RootLength ) )
				continue;
			const size_t own = ownMove( *entry );
			if ( Moves::None == own || entry->isDirectory() != mEvents[own].Info.isDirectory() ||
				 ( !arrivedBefore.empty() && arrivedBefore[own] == move ) ||
				 inside( mEvents[own].Info, destinationRoot, after.RootLength ) )
				continue;
			const std::string& from = mEvents[moves.SourceOf[own]].Info.Filepath;
			const size_t length = directoryLength( entry->Filepath );
			const size_t end = directoryLength( from );
			if ( end > before.RootLength && from[before.RootLength] == FileSystem::getOSSlash() &&
				 0 == from.compare( 0, before.RootLength, sourceRoot, 0, before.RootLength ) &&
				 length - after.RootLength == end - before.RootLength &&
				 0 == entry->Filepath.compare( after.RootLength, length - after.RootLength, from,
											   before.RootLength, end - before.RootLength ) )
				staying.insert( own );
		}
		// The entries that left the tree, by identity, with their moves; the directories among
		// them, and those that entered it, whose trees moved with them.
		std::unordered_map<FileIdentity, size_t, FileIdentityHash> leftTree;
		std::unordered_set<std::string> carriedOut, carriedIn;
		auto movedTrees = leaving.find( move );
		if ( movedTrees != leaving.end() ) {
			for ( size_t own : movedTrees->second ) {
				const FileInfo& entry = mEvents[moves.SourceOf[own]].Info;
				leftTree[entry.identity()] = own;
				if ( entry.isDirectory() && !staying.count( own ) ) {
					const size_t end = directoryLength( entry.Filepath );
					std::string path;
					if ( !inside( entry, sourceRoot, before.RootLength ) &&
						 inside( entry, destinationRoot, after.RootLength ) ) {
						// Compare the contents at the source's paths, even when the departure
						// was discovered after the directory arrived.
						path.reserve( before.RootLength + end - after.RootLength );
						path.append( sourceRoot, 0, before.RootLength );
						path.append( entry.Filepath, after.RootLength, end - after.RootLength );
					} else
						path.assign( entry.Filepath, 0, end );
					carriedOut.insert( std::move( path ) );
				}
			}
		}
		movedTrees = entering.find( move );
		if ( movedTrees != entering.end() )
			for ( size_t own : movedTrees->second )
				if ( mEvents[own].Info.isDirectory() )
					carriedIn.insert( mEvents[own].Info.Filepath.substr(
						0, directoryLength( mEvents[own].Info.Filepath ) ) );
		// Whether the entry moved with a directory that left or entered the tree.
		auto carried = []( const std::unordered_set<std::string>& directories,
						   const std::string& path ) {
			if ( directories.empty() )
				return false;
			for ( size_t slash = path.rfind( FileSystem::getOSSlash() );
				  slash != std::string::npos && slash > 0;
				  slash = path.rfind( FileSystem::getOSSlash(), slash - 1 ) )
				if ( directories.count( path.substr( 0, slash ) ) )
					return true;
			return false;
		};
		auto addBefore = [&]( const FileInfo& entry, bool known = false ) {
			if ( ( known || entry.Inode != 0 ) && inside( entry, sourceRoot, before.RootLength ) &&
				 ( !reportedSeparately( entry, before.RootLength, destinationRoot,
										after.RootLength ) ||
				   leftTree.count( entry.identity() ) ) &&
				 !carried( carriedOut, entry.Filepath ) )
				before.ById.push_back( { entry.identity(), &entry } );
		};
		// The snapshots given up, and the Deletes the move claimed: a generic watch reports one
		// for each entry of a directory it finds gone, which empties its snapshot, possibly
		// before its tree was given up.
		if ( ownTree ) {
			for ( const FileInfoList& list : tree->second )
				for ( const FileInfo& entry : list )
					addBefore( entry );
		} else {
			const std::vector<const FileInfo*>& index = *indexedSourceTree( tree->first );
			const std::string below =
				sourceRoot.substr( 0, before.RootLength ) + FileSystem::getOSSlash();
			for ( auto entry =
					  std::lower_bound( index.begin(), index.end(), below,
										[]( const FileInfo* info, const std::string& path ) {
											return info->Filepath < path;
										} );
				  entry != index.end() &&
				  0 == ( *entry )->Filepath.compare( 0, below.size(), below );
				  ++entry )
				addBefore( **entry );
		}
		// Known to the listener even without an identity, which a watch can miss when the entry
		// is renamed while it is listed: the comparison reports it deleted.
		auto deletes = claimed.find( move );
		if ( deletes != claimed.end() )
			for ( size_t i : deletes->second ) {
				const FileInfo& entry = mEvents[i].Info;
				addBefore( entry, true );
				// A directory inside it given up with its contents by its own watch, which found
				// it gone first: they were in the tree too.
				if ( !entry.isDirectory() || entry.Inode == 0 )
					continue;
				auto inner = mSourceTrees.find( entry.identity() );
				if ( inner != mSourceTrees.end() && inner != tree )
					for ( const FileInfoList& list : inner->second )
						for ( const FileInfo& child : list )
							addBefore( child );
			}
		// A generic watch reported the Delete of an entry that left: the move of its own paired
		// it, so the tree's move did not claim it.
		for ( const auto& left : leftTree )
			addBefore( mEvents[moves.SourceOf[left.second]].Info );
		std::unordered_map<FileIdentity, size_t, FileIdentityHash> superseded;
		auto held = heldDeletes.find( move );
		if ( held != heldDeletes.end() ) {
			for ( size_t h : held->second ) {
				addBefore( mHeld[h].Info );
				superseded[mHeld[h].Info.identity()] = h;
			}
		}
		held = heldAdds.find( move );
		if ( held != heldAdds.end() )
			for ( size_t h : held->second )
				superseded[mHeld[h].Info.identity()] = h;
		after.ById.reserve( destinationTree.size() );
		// The entries that leave the tree on moves of their own, from where they are in it:
		// unless the tree's source had them too, the listener was never told of them.
		std::vector<std::pair<const FileInfo*, size_t>>& leavingFromTree = mScratch.LeavingFromTree;
		leavingFromTree.clear();
		for ( const FileInfo* entry : destinationTree ) {
			if ( entry->Inode == 0 || !inside( *entry, destinationRoot, after.RootLength ) ||
				 carried( carriedIn, entry->Filepath ) )
				continue;
			if ( !reportedSeparately( *entry, after.RootLength, sourceRoot, before.RootLength ) ) {
				after.ById.push_back( { entry->identity(), entry } );
				continue;
			}
			const size_t own = ownMove( *entry );
			if ( staying.count( own ) ) {
				after.ById.push_back( { entry->identity(), entry } );
				continue;
			}
			const std::string& from = mEvents[moves.SourceOf[own]].Info.Filepath;
			const size_t length = directoryLength( entry->Filepath );
			if ( length == directoryLength( from ) &&
				 0 == entry->Filepath.compare( 0, length, from, 0, length ) )
				leavingFromTree.emplace_back( entry, own );
		}
		before.index();
		after.index();
		if ( history ) {
			if ( !history->Events.empty( move ) ) {
				before.indexPaths();
				after.indexPaths();
				history->reset( sourceRoot );
				history->Events.forEach( move, [&]( size_t position ) {
					if ( moves.MoveOf[position] != position ) {
						history->apply( mEvents[position] );
						return;
					}
					const Event& arrived = mEvents[position];
					const Event& from = mEvents[moves.SourceOf[position]];
					history->applyMove( arrived.Info, from.Info.Filepath );
					if ( !arrived.Info.isDirectory() ||
						 !inside( arrived.Info, sourceRoot, before.RootLength ) ) {
						return;
					}
					FileIdentity identity = from.Info.identity();
					const std::vector<const FileInfo*>* contents = indexedSourceTree( identity );
					if ( !contents ) {
						identity = enclosingRoot( roots, from.Info.Filepath, FileIdentity( 0, 0 ) );
						contents = indexedSourceTree( identity );
					}
					if ( contents ) {
						history->mergeTree( from.Info.Filepath, arrived.Info.Filepath, *contents,
											mScratch.RenamedAtHold, true );
					}
					auto claimedChild = claimed.find( position );
					if ( claimedChild != claimed.end() ) {
						std::vector<const FileInfo*>& entries = mScratch.Arrived;
						entries.clear();
						for ( size_t child : claimedChild->second ) {
							entries.push_back( &mEvents[child].Info );
						}
						history->mergeTree( from.Info.Filepath, arrived.Info.Filepath, entries,
											mScratch.RenamedAtHold );
					}
					auto changes = moves.Followers.find( position );
					if ( changes != moves.Followers.end() ) {
						history->apply( changes->second, mScratch.RenamedAtHold );
					}
				} );
				std::vector<const FileInfo*>& known = mScratch.Arrived;
				history->collect( before, after, known, mScratch.RenamedAtHold );
				before.ById.erase( std::remove_if( before.ById.begin(), before.ById.end(),
												   [&]( const TreeEntry& entry ) {
													   return !history->accepts( *entry.Info );
												   } ),
								   before.ById.end() );
				for ( const FileInfo* entry : known )
					addBefore( *entry, true );
				before.index();
				history->clear();
			}
		}
		// Delivered as an Add where it went: its source is a path the listener never had.
		for ( const auto& leaving : leavingFromTree )
			if ( !before.has( { leaving.first->identity(), leaving.first } ) )
				mEvents[moves.SourceOf[leaving.second]].Superseded = true;
		for ( size_t own : staying )
			mEvents[moves.SourceOf[own]].Superseded = true;
		for ( Event* added : unpairedDirectories ) {
			const FileIdentity identity = added->Info.identity();
			if ( before.directory( identity ) && !after.directory( identity ) )
				added->WithContents = true;
		}

		// An entry listed without identity, renamed while it was listed, on either side: at a
		// path below the root where the other side has an entry of its kind, which no other
		// entry of the other side's identity explains, it stayed where it was.
		{
			std::unordered_map<std::string, const FileInfo*>& unknownAfter = mScratch.UnknownAfter;
			unknownAfter.clear();
			for ( const FileInfo* entry : destinationTree )
				if ( entry->Inode == 0 && inside( *entry, destinationRoot, after.RootLength ) &&
					 !carried( carriedIn, entry->Filepath ) )
					unknownAfter.emplace( after.relative( entry ), entry );
			const bool unknownBefore =
				std::any_of( before.ById.begin(), before.ById.end(),
							 []( const TreeEntry& entry ) { return entry.Info->Inode == 0; } );
			if ( !unknownAfter.empty() || unknownBefore ) {
				std::unordered_map<std::string, size_t> afterAt;
				std::unordered_set<FileIdentity, FileIdentityHash> afterIds, beforeIds;
				for ( size_t a = 0; a < after.ById.size(); a++ ) {
					afterAt.emplace( after.relative( after.ById[a].Info ), a );
					afterIds.insert( after.ById[a].Identity );
				}
				for ( const TreeEntry& entry : before.ById )
					if ( entry.Info->Inode != 0 )
						beforeIds.insert( entry.Identity );
				std::vector<bool> stayed( after.ById.size(), false );
				before.ById.erase(
					std::remove_if(
						before.ById.begin(), before.ById.end(),
						[&]( const TreeEntry& entry ) {
							const std::string place = before.relative( entry.Info );
							if ( entry.Info->Inode != 0 ) {
								auto unknown = unknownAfter.find( place );
								return unknown != unknownAfter.end() &&
									   unknown->second->isDirectory() ==
										   entry.Info->isDirectory() &&
									   !afterIds.count( entry.Identity );
							}
							auto known = afterAt.find( place );
							if ( known == afterAt.end() ||
								 after.ById[known->second].Info->isDirectory() !=
									 entry.Info->isDirectory() ||
								 beforeIds.count( after.ById[known->second].Identity ) )
								return false;
							stayed[known->second] = true;
							return true;
						} ),
					before.ById.end() );
				size_t kept = 0;
				for ( size_t a = 0; a < after.ById.size(); a++ )
					if ( !stayed[a] )
						after.ById[kept++] = after.ById[a];
				after.ById.resize( kept );
			}
		}

		// The entries whose path below the root differs, by identity and kind. Hard links share
		// one: the links whose paths match are kept, and the rest are deleted and created.
		auto samePlace = [&]( const FileInfo* a, const FileInfo* b ) {
			return a->Filepath.compare( before.RootLength, std::string::npos, b->Filepath,
										after.RootLength, std::string::npos ) == 0;
		};
		std::vector<std::pair<const FileInfo*, const FileInfo*>> differing;
		const FileInfo* const none = NULL;
		// An entry that left the tree on a move of its own, found in the destination's tree too:
		// it came back after that move, from where the move put it. Not where the tree's source
		// had it: it is deleted from there, and arrived.
		auto cameBack = [&]( const FileInfo* entry ) {
			if ( leftTree.empty() )
				return false;
			auto left = leftTree.find( entry->identity() );
			return left != leftTree.end() && !staying.count( left->second );
		};
		for ( size_t b = 0, a = 0; b < before.ById.size() || a < after.ById.size(); ) {
			const TreeEntry& key =
				b < before.ById.size() &&
						( a == after.ById.size() || before.ById[b].before( after.ById[a] ) )
					? before.ById[b]
					: after.ById[a];
			size_t bEnd = b, aEnd = a;
			while ( bEnd < before.ById.size() && before.ById[bEnd].sameEntry( key ) )
				bEnd++;
			while ( aEnd < after.ById.size() && after.ById[aEnd].sameEntry( key ) )
				aEnd++;
			if ( bEnd - b <= 1 && aEnd - a <= 1 ) {
				// The common case, without allocating.
				if ( bEnd == b )
					differing.emplace_back( none, after.ById[a].Info );
				else if ( aEnd == a )
					differing.emplace_back( before.ById[b].Info, none );
				else if ( cameBack( before.ById[b].Info ) ) {
					differing.emplace_back( before.ById[b].Info, none );
					differing.emplace_back( none, after.ById[a].Info );
				} else if ( !samePlace( before.ById[b].Info, after.ById[a].Info ) )
					differing.emplace_back( before.ById[b].Info, after.ById[a].Info );
			} else {
				// Both ends are sorted by path below the root: the links at the same path are
				// found in one pass.
				std::vector<const FileInfo*> gone, come;
				for ( size_t i = b, j = a; i < bEnd || j < aEnd; ) {
					const int order = i == bEnd	  ? 1
									  : j == aEnd ? -1
												  : before.ById[i].Info->Filepath.compare(
														before.RootLength, std::string::npos,
														after.ById[j].Info->Filepath,
														after.RootLength, std::string::npos );
					if ( 0 == order ) {
						i++;
						j++;
					} else if ( order < 0 ) {
						gone.push_back( before.ById[i++].Info );
					} else {
						come.push_back( after.ById[j++].Info );
					}
				}
				if ( gone.size() == 1 && come.size() == 1 ) {
					differing.emplace_back( gone[0], come[0] );
				} else {
					for ( const FileInfo* entry : gone )
						differing.emplace_back( entry, none );
					for ( const FileInfo* entry : come )
						differing.emplace_back( none, entry );
				}
			}
			b = bEnd;
			a = aEnd;
		}
		if ( differing.empty() )
			continue;
		before.indexPaths();
		after.indexPaths();

		TreeChanges& changes = moves.Followers[move];
		changes.DestinationRoot = destinationRoot.substr( 0, after.RootLength );
		changes.SourceLength = before.RootLength;
		TreePlanner planner( before, after, changes );
		for ( const auto& entry : differing )
			planner.consider( entry.first, entry.second );
		// A directory replaced by another at the same path: the entries it held moved out of it,
		// even those whose path is the same.
		std::set<std::string> replaced;
		for ( const auto& entry : differing ) {
			if ( entry.first && entry.first->isDirectory() ) {
				const std::string place = before.relative( entry.first );
				const FileInfo* now = after.atPath( place );
				if ( now && now->isDirectory() && now->identity() != entry.first->identity() )
					replaced.insert( place );
			}
		}
		for ( const std::string& place : replaced ) {
			const std::string prefix = place + FileSystem::getOSSlash();
			const size_t length = before.RootLength;
			auto it = std::lower_bound( before.ByPath.begin(), before.ByPath.end(), prefix,
										[length]( const FileInfo* entry, const std::string& path ) {
											return entry->Filepath.compare(
													   length, std::string::npos, path ) < 0;
										} );
			for ( ; it != before.ByPath.end(); ++it ) {
				const std::string relative = before.relative( *it );
				if ( relative.compare( 0, prefix.size(), prefix ) != 0 )
					break;
				if ( relative.find( FileSystem::getOSSlash(), prefix.size() ) != std::string::npos )
					continue;
				const FileInfo* now = after.atPath( relative );
				if ( now && now->identity() == ( *it )->identity() &&
					 kindOf( now ) == kindOf( *it ) )
					planner.consider( *it, now );
			}
		}

		if ( !planner.plan() ) {
			// Directories that wait for one another, which events cannot order: the tree is
			// reported replaced, every entry deleted, each before its parent, then created.
			changes.Changes.clear();
			for ( auto entry = before.ByPath.rbegin(); entry != before.ByPath.rend(); ++entry )
				changes.Changes.push_back(
					{ Actions::Delete, *entry, NULL, "", "", Moves::None, Moves::None } );
			for ( const FileInfo* entry : after.ByPath )
				changes.Changes.push_back(
					{ Actions::Add, entry, NULL, "", "", Moves::None, Moves::None } );
		}
		for ( TreeChange& change : changes.Changes ) {
			if ( Actions::Moved == change.ActionType )
				continue;
			// Only where the change reports it: the tree is compared as it was before the held
			// events, and an entry the held events moved is still to be reported where it went.
			auto replaced = superseded.find( change.Entry->identity() );
			if ( replaced != superseded.end() &&
				 ( Actions::Delete == change.ActionType ) ==
					 ( Actions::Delete == mHeld[replaced->second].ActionType ) &&
				 samePath( change.Entry->Filepath, mHeld[replaced->second].Info.Filepath ) )
				change.Held = replaced->second;
			if ( Actions::Delete != change.ActionType || leftTree.empty() )
				continue;
			auto left = leftTree.find( change.Entry->identity() );
			if ( left != leftTree.end() )
				change.Leaving = left->second;
		}
		dropDeletesNamedLater( moves, move, changes );
		if ( changes.Changes.empty() )
			moves.Followers.erase( move );
	}
}

void FileActionBatch::deliverEvent( FileWatchListener* listener, size_t index ) {
	const Event& event = mEvents[index];
	if ( event.Canceled || event.Superseded )
		return;
	FileWatchListener* target = event.Listener ? event.Listener : listener;
	if ( target )
		target->handleFileAction( event.Watch, event.Directory, event.Filename, event.ActionType,
								  event.OldFilename );
}

void FileActionBatch::deliver( FileWatchListener* listener, const Moves* moves ) {
	// Indexed, and the flags read at each step: a listener may cancel events of a removed watch.
	// The directories delivered as Adds of what they hold: what moves into them afterwards was
	// reported with them.
	std::unordered_set<std::string>& addedTrees = mScratch.AddedTrees;
	addedTrees.clear();
	// The source directories of the trees' changes delivered as Deletes: what moves out of them
	// afterwards left with them.
	std::unordered_set<std::string>& deletedTrees = mScratch.DeletedTrees;
	deletedTrees.clear();
	// Whether the path is below one of the directories, each given with a final separator: its
	// own prefixes are looked up, as many as its depth.
	auto inside = []( const std::unordered_set<std::string>& trees, const std::string& path ) {
		if ( trees.empty() )
			return false;
		for ( size_t slash = path.find( FileSystem::getOSSlash() ); slash != std::string::npos;
			  slash = path.find( FileSystem::getOSSlash(), slash + 1 ) )
			if ( trees.count( path.substr( 0, slash + 1 ) ) )
				return true;
		return false;
	};

	// Reports what a directory delivered as an Add holds, which a Moved event would have said:
	// what moves into it afterwards was reported with it.
	auto addContents = [&]( FileWatchListener* target, size_t i ) {
		const Event& directory = mEvents[i];
		std::vector<const FileInfo*>& contents = mScratch.Contents;
		contents.clear();
		if ( !directory.Info.isDirectory() || NULL == directory.Owner ||
			 !directory.Owner->collectTree( directory.Info.Filepath, &contents ) )
			return;
		addedTrees.insert(
			directory.Info.Filepath.substr( 0, directoryLength( directory.Info.Filepath ) ) +
			FileSystem::getOSSlash() );
		std::sort( contents.begin(), contents.end(), []( const FileInfo* a, const FileInfo* b ) {
			return a->Filepath < b->Filepath;
		} );
		for ( const FileInfo* entry : contents ) {
			if ( directory.Canceled )
				break;
			target->handleFileAction(
				directory.Watch, FileSystem::pathRemoveFileName( entry->Filepath ),
				FileSystem::fileNameFromPath( entry->Filepath ), Actions::Add, "" );
		}
	};

	// An event that is not a half of a move.
	// Filled when there are moves: the native directory renames, and whether each was delivered.
	std::vector<size_t>& renames = mScratch.Renames;
	renames.clear();
	std::vector<bool>& renamed = mScratch.Renamed;
	renamed.clear();
	auto deliverOrdinary = [&]( size_t i ) {
		const Event& event = mEvents[i];
		// Known to the listener once delivered: not when canceled or superseded, decided before
		// the callback, which may cancel what it has already received.
		if ( !renamed.empty() && Actions::Moved == event.ActionType && !event.Canceled &&
			 !event.Superseded )
			renamed[i] = true;
		if ( Actions::Add == event.ActionType && inside( addedTrees, event.Info.Filepath ) )
			return;
		deliverEvent( listener, i );
		FileWatchListener* target = event.Listener ? event.Listener : listener;
		if ( target && !event.Canceled && event.WithContents )
			addContents( target, i );
	};

	if ( !moves ) {
		for ( size_t i = 0; i < mEvents.size(); i++ )
			deliverOrdinary( i );
		if ( mScratch.PriorSource )
			mScratch.PriorSource->endPass();
		clear();
		return;
	}

	// A move is delivered as a Moved event at its destination's position. Its source events,
	// the Delete and those inside a moved directory, are reported by it, unless a listener
	// removes the destination's registration before then: the move falls apart, and the source
	// events are delivered on their own. Until the move is resolved, the later events of the
	// source's registration wait behind them, so that every registration keeps its order: a
	// Delete must not follow the Add of a new file at the same path. A move whose source is
	// removed is still delivered: it happened while both were registered.
	// By event position: moves are resolved at their Add; ordinary events are resolved
	// when processed, so a directory move can wait for earlier events of its source watch.
	std::vector<MoveState>& state = mScratch.State;
	state.assign( mEvents.size(), MoveState::Unresolved );
	// The moves of their own that left a moved tree after its Moved event: the tree's changes
	// reported the entry deleted, so they are reported as Adds, and their sources not at all.
	std::vector<bool>& converted = mScratch.Converted;
	converted.assign( mEvents.size(), false );
	// The directory renames a watch found itself, in delivery order. A move delivered before one
	// that renamed a directory holding its source gives the source at the name the listener knows.
	for ( size_t i = 0; i < mEvents.size(); i++ )
		if ( Actions::Moved == mEvents[i].ActionType && Moves::None == moves->MoveOf[i] &&
			 mEvents[i].Info.isDirectory() )
			renames.push_back( i );
	renamed.assign( renames.empty() ? 0 : mEvents.size(), false );
	// The renames not delivered yet are undone, latest first: those held to the next pass come
	// after this delivery's. Not delivered, whether it will be or was canceled, a rename is
	// unknown to the listener. By position in that order: this delivery's, then the held ones.
	std::vector<size_t>& heldRenames = mScratch.HeldRenames;
	heldRenames.clear();
	for ( size_t h = 0; h < mHeld.size(); h++ )
		if ( Actions::Moved == mHeld[h].ActionType && mHeld[h].Info.isDirectory() )
			heldRenames.push_back( h );
	auto renameAt = [&]( size_t position ) -> const Event& {
		return position < renames.size() ? mEvents[renames[position]]
										 : mHeld[heldRenames[position - renames.size()]];
	};
	// The positions of the renames by the path they renamed to, in order: a source's parent
	// directories are looked up, as many as its depth.
	std::unordered_map<std::string, std::vector<size_t>>& renamesTo = mScratch.RenamesTo;
	renamesTo.clear();
	const size_t renameCount = renames.size() + heldRenames.size();
	for ( size_t position = 0; position < renameCount; position++ ) {
		const std::string& to = renameAt( position ).Info.Filepath;
		renamesTo[to.substr( 0, directoryLength( to ) )].push_back( position );
	}
	auto knownSource = [&]( const Event& source ) {
		std::string path( source.Info.Filepath );
		// Released from a previous pass, the source has the names of then: the renames of its
		// registration delivered since, later than it, renamed a directory holding it.
		if ( source.Released ) {
			const size_t at = static_cast<size_t>( &source - mEvents.data() );
			auto sameRegistration = [&]( const Event& rename ) {
				return rename.Owner || source.Owner ? rename.Owner == source.Owner
													: rename.Watch == source.Watch;
			};
			// The renames of its registration held with it, earlier than it, not delivered yet:
			// it has their names, still unknown. Undone, latest first.
			for ( size_t k = renames.size(); k-- > 0; ) {
				const size_t r = renames[k];
				const Event& rename = mEvents[r];
				if ( r >= at || renamed[r] || rename.OldFilename.empty() ||
					 !sameRegistration( rename ) )
					continue;
				const std::string& to = rename.Info.Filepath;
				const size_t length = directoryLength( to );
				if ( path.size() > length && 0 == path.compare( 0, length, to, 0, length ) &&
					 path[length] == FileSystem::getOSSlash() ) {
					std::string from( rename.OldFilename[0] == FileSystem::getOSSlash()
										  ? rename.OldFilename
										  : FileSystem::pathRemoveFileName( to ) +
												rename.OldFilename );
					from.resize( directoryLength( from ) );
					path.replace( 0, length, from );
				}
			}
			for ( size_t r : renames ) {
				const Event& rename = mEvents[r];
				if ( r <= at || !renamed[r] || rename.OldFilename.empty() ||
					 !sameRegistration( rename ) )
					continue;
				std::string from( rename.OldFilename[0] == FileSystem::getOSSlash()
									  ? rename.OldFilename
									  : FileSystem::pathRemoveFileName( rename.Info.Filepath ) +
											rename.OldFilename );
				from.resize( directoryLength( from ) );
				if ( path.size() > from.size() && 0 == path.compare( 0, from.size(), from ) &&
					 path[from.size()] == FileSystem::getOSSlash() ) {
					const std::string& to = rename.Info.Filepath;
					path.replace( 0, from.size(), to, 0, directoryLength( to ) );
				}
			}
			return path;
		}
		// Each rename undone is earlier than the one before it.
		for ( size_t before = renameCount; !renamesTo.empty(); ) {
			size_t latest = Moves::None;
			size_t length = 0;
			for ( size_t slash = path.find( FileSystem::getOSSlash(), 1 );
				  slash != std::string::npos;
				  slash = path.find( FileSystem::getOSSlash(), slash + 1 ) ) {
				auto found = renamesTo.find( path.substr( 0, slash ) );
				if ( found == renamesTo.end() )
					continue;
				for ( size_t k = found->second.size(); k-- > 0; ) {
					const size_t position = found->second[k];
					const Event& rename = renameAt( position );
					// In the source's registration: kqueue reports each directory of one with its
					// own ID.
					if ( position >= before ||
						 ( position < renames.size() && renamed[renames[position]] ) ||
						 ( rename.Owner || source.Owner ? rename.Owner != source.Owner
														: rename.Watch != source.Watch ) )
						continue;
					if ( Moves::None == latest || position > latest ) {
						latest = position;
						length = slash;
					}
					break;
				}
			}
			if ( Moves::None == latest )
				break;
			const Event& rename = renameAt( latest );
			const std::string from( !rename.OldFilename.empty() &&
											rename.OldFilename[0] == FileSystem::getOSSlash()
										? rename.OldFilename
										: rename.Directory + rename.OldFilename );
			path = from.substr( 0, directoryLength( from ) ) + path.substr( length );
			before = latest;
		}
		return path;
	};
	for ( size_t i = 0; i < mEvents.size(); i++ )
		if ( moves->MoveOf[i] == i && mEvents[moves->SourceOf[i]].Superseded )
			converted[i] = true;
	// The events waiting for a move, by registration. The registrations stay, with no event,
	// from one delivery to the next; a listener may remove one meanwhile, which must not
	// invalidate the queue being emptied. Their number is bounded by clearing them all.
	std::unordered_map<Watcher*, WaitingEvents>& waiting = mScratch.Waiting;
	if ( waiting.size() > 64 )
		waiting.clear();
	for ( auto& queue : waiting ) {
		queue.second.Events.clear();
		queue.second.Front = 0;
	}
	size_t& waitingOwners = mScratch.WaitingOwners;
	waitingOwners = 0;

	// A directory's Delete waits for the moves out of it, or a listener would no longer find
	// their sources. A directory move waits for independent Deletes inside its source tree:
	// a released child Delete may itself wait for a file move, and must precede its parent's
	// Moved event even when another queued event hides that Delete at the source watch.
	// Two path-sorted ranges share the same arrays: independent directory Deletes, then moves
	// by source path. Nested directories share ranges instead of copying dependencies per depth.
	std::vector<size_t>& dependencies = mScratch.SortedDependencies;
	dependencies.clear();
	// For each position, one at or after it such that every prerequisite in between is resolved.
	std::vector<size_t>& resolvedUntil = mScratch.ResolvedUntil;
	resolvedUntil.clear();
	// By event, its prerequisite range in dependencies, or None.
	std::vector<std::pair<size_t, size_t>>& prerequisites = mScratch.Prerequisites;
	prerequisites.clear();
	// A directory move whose Add was reported otherwise: what remains of it is its source's
	// Delete, which waits for the moves out of it as well.
	auto onlyDeletes = [&]( size_t i ) {
		return moves->MoveOf[i] == i && ( mEvents[i].Canceled || mEvents[i].Superseded );
	};
	bool deletesDirectories = false;
	for ( size_t i = 0; i < mEvents.size() && !deletesDirectories; i++ )
		deletesDirectories = ( ( Actions::Delete == mEvents[i].ActionType &&
								 Moves::None == moves->MoveOf[i] ) ||
							   onlyDeletes( i ) ) &&
							 mEvents[i].Info.isDirectory();
	if ( deletesDirectories ) {
		std::vector<std::pair<const std::string*, size_t>>& sources = mScratch.Sources;
		sources.clear();
		for ( size_t i = 0; i < mEvents.size(); i++ )
			if ( Actions::Delete == mEvents[i].ActionType && Moves::None == moves->MoveOf[i] &&
				 mEvents[i].Info.isDirectory() )
				sources.emplace_back( &mEvents[i].Info.Filepath, i );
		const size_t deletes = sources.size();
		for ( size_t i = 0; i < mEvents.size(); i++ )
			if ( moves->MoveOf[i] == i )
				sources.emplace_back( &mEvents[moves->SourceOf[i]].Info.Filepath, i );
		prerequisites.assign( mEvents.size(), std::make_pair( Moves::None, Moves::None ) );
		auto byPath = []( const std::pair<const std::string*, size_t>& a,
						  const std::pair<const std::string*, size_t>& b ) {
			return *a.first < *b.first;
		};
		std::sort( sources.begin(), sources.begin() + deletes, byPath );
		std::sort( sources.begin() + deletes, sources.end(), byPath );
		dependencies.reserve( sources.size() );
		for ( const auto& source : sources )
			dependencies.push_back( source.second );
		resolvedUntil.resize( dependencies.size() );
		for ( size_t position = 0; position < resolvedUntil.size(); position++ )
			resolvedUntil[position] = position;
		// Search for the virtual key "directory + separator" without allocating it. The
		// separator's successor is the upper bound, excluding prefix siblings such as dir-x.
		auto firstFrom = [&sources]( const std::string& directory, unsigned char separator,
									 size_t begin, size_t end ) {
			const size_t length = directoryLength( directory );
			return static_cast<size_t>(
				std::lower_bound(
					sources.begin() + begin, sources.begin() + end, directory,
					[length, separator]( const std::pair<const std::string*, size_t>& entry,
										 const std::string& value ) {
						const int compared = entry.first->compare( 0, length, value, 0, length );
						return compared < 0 ||
							   ( compared == 0 && ( entry.first->size() == length ||
													static_cast<unsigned char>(
														( *entry.first )[length] ) < separator ) );
					} ) -
				sources.begin() );
		};
		for ( size_t i = 0; i < mEvents.size(); i++ ) {
			const Event& event = mEvents[i];
			const bool broken = onlyDeletes( i );
			const bool deleted =
				( Actions::Delete == event.ActionType && Moves::None == moves->MoveOf[i] ) ||
				broken;
			if ( !event.Info.isDirectory() || ( !deleted && moves->MoveOf[i] != i ) )
				continue;
			// The paths below the directory start with it and a separator: they sort from
			// there up to the same path with the separator's successor.
			const std::string& path = deleted && !broken
										  ? event.Info.Filepath
										  : mEvents[moves->SourceOf[i]].Info.Filepath;
			const size_t begin = deleted ? deletes : 0;
			const size_t end = deleted ? sources.size() : deletes;
			const unsigned char separator = FileSystem::getOSSlash();
			const size_t first = firstFrom( path, separator, begin, end );
			const size_t last = firstFrom( path, separator + 1, begin, end );
			if ( first < last )
				prerequisites[i] = std::make_pair( first, last );
		}
	}
	// Resolved entries are skipped and path-compressed for later lookups of shared ranges.
	// @return The position of the first prerequisite that may be unresolved.
	auto firstUnresolved = [&]( size_t position ) {
		size_t found = position;
		while ( found < dependencies.size() && MoveState::Unresolved != state[dependencies[found]] )
			found = std::max( resolvedUntil[found], found + 1 );
		for ( size_t at = position; at < found; ) {
			const size_t after = std::max( resolvedUntil[at], at + 1 );
			resolvedUntil[at] = found;
			at = after;
		}
		return found;
	};

	// The absolute source of a Moved event. Resolving it climbs the source's directory until a
	// directory that still exists, as deep as a deleted tree goes: each directory is resolved once,
	// and the moves out of it share the result.
	std::unordered_map<std::string, std::string>& canonicalDirectories =
		mScratch.CanonicalDirectories;
	canonicalDirectories.clear();
	auto canonicalSource = [&canonicalDirectories]( const std::string& path ) {
		const std::string name( FileSystem::fileNameFromPath( path ) );
		// A path with a final separator does not end with its name: resolved on its own.
		if ( name.empty() || path.size() < name.size() ||
			 0 != path.compare( path.size() - name.size(), name.size(), name ) )
			return FileSystem::canonicalSourcePath( path );
		const std::string directory( path.substr( 0, path.size() - name.size() ) );
		auto known = canonicalDirectories.find( directory );
		if ( known != canonicalDirectories.end() )
			return known->second + name;
		const std::string canonical( FileSystem::canonicalSourcePath( path ) );
		// The name is kept at the end: what comes before it is the directory's.
		canonicalDirectories.emplace( directory,
									  canonical.substr( 0, canonical.size() - name.size() ) );
		return canonical;
	};

	// Whether a source event of a move waits for its destination. Not when both belong to one
	// registration, which is removed with both, or when the move is resolved. A deleted
	// directory waits for the moves out of it. A directory's destination also waits for earlier
	// queued source events: a released child Delete must keep naming a path that still exists.
	// @return The event it waits for, or None.
	auto blocker = [&]( size_t i ) {
		const size_t move = moves->MoveOf[i];
		if ( mScratch.PriorSource ) {
			auto& earlier = mScratch.PriorSource->Events;
			const size_t* event = earlier.front( i );
			while ( event && MoveState::Unresolved != state[*event] ) {
				earlier.popFront( i );
				event = earlier.front( i );
			}
			if ( event )
				return *event;
		}
		if ( !prerequisites.empty() && Moves::None != prerequisites[i].first ) {
			const size_t position = firstUnresolved( prerequisites[i].first );
			if ( position < prerequisites[i].second )
				return dependencies[position];
		}
		if ( Moves::None == move )
			return Moves::None;
		return move != i && mEvents[move].Owner != mEvents[i].Owner &&
					   MoveState::Unresolved == state[move]
				   ? move
				   : Moves::None;
	};

	// A half of a move delivered on its own: not an Add inside a directory delivered with what it
	// holds, which reported it already.
	auto deliverHalf = [&]( size_t i ) {
		if ( Actions::Add == mEvents[i].ActionType && inside( addedTrees, mEvents[i].Info.Filepath ) )
			return;
		deliverEvent( listener, i );
	};

	auto process = [&]( size_t i ) {
		const size_t move = moves->MoveOf[i];
		if ( Moves::None == move ) {
			deliverOrdinary( i );
			state[i] = MoveState::Delivered;
		} else if ( move != i ) {
			if ( MoveState::Broken == state[move] && !converted[move] )
				deliverHalf( i );
		} else if ( mEvents[i].Canceled || mEvents[i].Superseded ) {
			// A move whose Add a moved tree's changes already reported: what remains of it is
			// its source's Delete. A source of the same registration before it did not wait for
			// it, and was passed over: delivered now.
			state[i] = MoveState::Broken;
			const size_t source = moves->SourceOf[i];
			if ( source < i && mEvents[source].Owner == mEvents[i].Owner && !converted[i] )
				deliverEvent( listener, source );
		} else {
			state[i] = MoveState::Delivered;
			const Event& destination = mEvents[i];
			FileWatchListener* target = destination.Listener ? destination.Listener : listener;
			if ( inside( addedTrees, destination.Info.Filepath ) ) {
				// Reported with that directory: what remains is its source's Delete, unless the
				// source was already reported deleted.
				const size_t source = moves->SourceOf[i];
				if ( !converted[i] && !inside( deletedTrees, mEvents[source].Info.Filepath ) ) {
					deliverEvent( listener, source );
					mEvents[source].Superseded = true;
				}
				return;
			}
			if ( inside( deletedTrees, mEvents[moves->SourceOf[i]].Info.Filepath ) )
				converted[i] = true;
			// A move inside a directory move, from where that move's Moved event put it.
			std::string oldPath;
			// An enclosing move delivered as an Add, or not yet, did not move the entry for the
			// listener: the next one out may have.
			auto enclosing = moves->Within.find( i );
			while ( enclosing != moves->Within.end() &&
					!( MoveState::Delivered == state[enclosing->second] &&
					   !converted[enclosing->second] ) )
				enclosing = moves->Within.find( enclosing->second );
			if ( enclosing != moves->Within.end() ) {
				const size_t outer = enclosing->second;
				const Event& moved = mEvents[outer];
				// Where no watch reports what is inside it, the entry arrives from outside
				// the watched directories: an Add, its Delete is the directory's move.
				if ( NULL != moved.Owner &&
					 !moved.Owner->collectTree( moved.Info.Filepath, NULL ) ) {
					converted[i] = true;
				} else {
					const std::string& from = mEvents[moves->SourceOf[outer]].Info.Filepath;
					oldPath =
						moved.Info.Filepath.substr( 0, directoryLength( moved.Info.Filepath ) ) +
						mEvents[moves->SourceOf[i]].Info.Filepath.substr( directoryLength( from ) );
				}
			}
			// A rename within one directory of a watch, by the name alone, as a watch reports it.
			if ( oldPath.empty() ) {
				const Event& source = mEvents[moves->SourceOf[i]];
				if ( source.Watch == destination.Watch &&
					 source.Directory == destination.Directory )
					oldPath = source.Filename;
			}
			if ( target && converted[i] ) {
				target->handleFileAction( destination.Watch, destination.Directory,
										  destination.Filename, Actions::Add, "" );
				addContents( target, i );
			} else if ( target ) {
				const Event& source = mEvents[moves->SourceOf[i]];
				target->handleFileAction(
					destination.Watch, destination.Directory, destination.Filename, Actions::Moved,
					oldPath.empty() ? canonicalSource( knownSource( source ) ) : oldPath );
				// What changed inside a moved directory, unless a listener removed its
				// registration meanwhile.
				auto followers = moves->Followers.find( i );
				if ( followers != moves->Followers.end() ) {
					const TreeChanges& changes = followers->second;
					for ( const TreeChange& change : changes.Changes ) {
						if ( mEvents[i].Canceled )
							break;
						if ( Moves::None != change.Leaving ) {
							if ( MoveState::Unresolved != state[change.Leaving] )
								continue;
							converted[change.Leaving] = true;
						}
						if ( Moves::None != change.Held )
							mHeld[change.Held].Superseded = true;
						if ( Actions::Delete == change.ActionType && change.Entry->isDirectory() )
							deletedTrees.insert(
								change.Entry->Filepath.substr(
									0, directoryLength( change.Entry->Filepath ) ) +
								FileSystem::getOSSlash() );
						const std::string path = changes.pathFor( change );
						const std::string oldPath = changes.oldPathFor( change );
						target->handleFileAction(
							destination.Watch, FileSystem::pathRemoveFileName( path ),
							FileSystem::fileNameFromPath( path ), change.ActionType, oldPath );
					}
				}
			}
		}
	};

	// The registrations whose waiting events start with one that waits for an event, by it.
	ListsByPosition<Watcher*>& blockedBy = mScratch.BlockedBy;
	blockedBy.reset( mEvents.size() );

	// An event was resolved: delivers the waiting events that no longer wait, those of the
	// registrations it blocked, and of those the events resolved meanwhile blocked.
	auto release = [&]( size_t resolved ) {
		std::vector<Watcher*>& unblocked = mScratch.Unblocked;
		unblocked.clear();
		auto wake = [&]( size_t move ) {
			blockedBy.forEach( move,
							   [&unblocked]( Watcher* owner ) { unblocked.push_back( owner ); } );
			blockedBy.drop( move );
		};
		wake( resolved );
		while ( !unblocked.empty() ) {
			Watcher* owner = unblocked.back();
			unblocked.pop_back();
			auto it = waiting.find( owner );
			if ( it == waiting.end() || it->second.empty() )
				continue;
			WaitingEvents& queue = it->second;
			size_t move = Moves::None;
			while ( !queue.empty() &&
					Moves::None == ( move = blocker( queue.Events[queue.Front] ) ) ) {
				const size_t i = queue.Events[queue.Front++];
				process( i );
				if ( MoveState::Unresolved != state[i] )
					wake( i );
			}
			if ( queue.empty() ) {
				queue.Events.clear();
				queue.Front = 0;
				waitingOwners--;
			} else {
				blockedBy.append( move, owner );
			}
		}
	};

	// Whether the event is inside the source tree of the move that the queue waits for, collected
	// before its departure, and the queue holds only the events that move claimed.
	auto changesBeforeMove = [&]( const WaitingEvents& queue, size_t i ) {
		const size_t move = blocker( queue.Events[queue.Front] );
		if ( Moves::None == move || moves->MoveOf[move] != move )
			return false;
		const Event& source = mEvents[moves->SourceOf[move]];
		if ( i > moves->SourceOf[move] || source.Owner != mEvents[i].Owner )
			return false;
		const std::string& path = mEvents[i].Info.Filepath;
		const size_t length = directoryLength( source.Info.Filepath );
		if ( path.size() < length || 0 != path.compare( 0, length, source.Info.Filepath, 0, length ) ||
			 ( path.size() > length && path[length] != FileSystem::getOSSlash() ) )
			return false;
		for ( size_t k = queue.Front; k < queue.Events.size(); k++ )
			if ( moves->MoveOf[queue.Events[k]] != move )
				return false;
		return true;
	};

	for ( size_t i = 0; i < mEvents.size(); i++ ) {
		if ( waitingOwners > 0 ) {
			auto queue = waiting.find( mEvents[i].Owner );
			if ( queue != waiting.end() && !queue->second.empty() ) {
				// The move its registration's queue waits for, as a directory's Delete waits for
				// a move out of it to the same registration: delivered ahead of the queue, or
				// each waits for the other.
				if ( moves->MoveOf[i] == i &&
					 blocker( queue->second.Events[queue->second.Front] ) == i &&
					 Moves::None == blocker( i ) ) {
					process( i );
					release( i );
					continue;
				}
				// A change inside a directory that moved, found before its departure, while
				// the queue holds only what that move reports: it happened before the move, at
				// the paths the listener still knows.
				if ( Moves::None == moves->MoveOf[i] && Moves::None == blocker( i ) &&
					 changesBeforeMove( queue->second, i ) ) {
					process( i );
					if ( MoveState::Unresolved != state[i] )
						release( i );
					continue;
				}
				queue->second.Events.push_back( i );
				continue;
			}
		}
		const size_t move = blocker( i );
		if ( Moves::None != move ) {
			WaitingEvents& queue = waiting[mEvents[i].Owner];
			queue.Events.push_back( i );
			waitingOwners++;
			blockedBy.append( move, mEvents[i].Owner );
			continue;
		}
		process( i );
		if ( waitingOwners > 0 && MoveState::Unresolved != state[i] )
			release( i );
	}

	if ( waitingOwners > 0 ) {
		std::vector<size_t>& rest = mScratch.Rest;
		rest.clear();
		for ( const auto& queue : waiting )
			rest.insert( rest.end(), queue.second.Events.begin() + queue.second.Front,
						 queue.second.Events.end() );
		std::sort( rest.begin(), rest.end() );
		std::vector<bool>& inRest = mScratch.InRest;
		inRest.assign( mEvents.size(), false );
		std::vector<bool>& unresolved = mScratch.Unresolved;
		unresolved.assign( mEvents.size(), false );
		for ( size_t i : rest ) {
			inRest[i] = true;
			const size_t move = moves->MoveOf[i];
			if ( Moves::None != move && move != i && MoveState::Unresolved == state[move] )
				unresolved[move] = true;
		}
		// The skipped events of each unresolved destination's registration, in order.
		ListsByPosition<size_t>& skipped = mScratch.Skipped;
		skipped.reset( mEvents.size() );
		for ( size_t j = 0; j < mEvents.size(); j++ ) {
			const size_t move = moves->MoveOf[j];
			if ( Moves::None != move && move != j && unresolved[move] && !inRest[j] &&
				 mEvents[j].Owner == mEvents[move].Owner )
				skipped.append( move, j );
		}
		for ( size_t i : rest ) {
			const size_t move = moves->MoveOf[i];
			if ( Moves::None == move || !unresolved[move] ) {
				process( i );
				continue;
			}
			// Split into its halves: a moved tree's changes delivered meanwhile do not report its
			// source leaving again.
			if ( move != i ) {
				if ( !converted[move] ) {
					deliverHalf( i );
					state[move] = MoveState::Broken;
				}
				continue;
			}
			state[i] = MoveState::Broken;
			deliverHalf( i );
			skipped.forEach( i, [&]( size_t j ) { deliverHalf( j ); } );
		}
	}
	if ( mScratch.PriorSource )
		mScratch.PriorSource->endPass();
	clear();
}

void FileActionBatch::dispatch( FileWatchListener* listener, bool detectMoves ) {
	Moves& moves = mMoves;
	bool hasMoves = detectMoves && matchMoves( moves );
	if ( hasMoves )
		followEnclosingMoves( moves );
	const size_t events = mEvents.size();
	deliver( listener, hasMoves ? &moves : NULL );
	releaseScratch( events );
}

} // namespace efsw
