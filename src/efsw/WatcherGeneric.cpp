#include <efsw/DirWatcherGeneric.hpp>
#include <efsw/FileSystem.hpp>
#include <efsw/WatcherGeneric.hpp>

namespace efsw {

WatcherGeneric::WatcherGeneric( WatchID id, const std::string& directory, FileWatchListener* fwl,
								FileWatcherImpl* fw, bool recursive,
								bool reportCrossDirectoryMoves ) :
	Watcher( id, directory, fwl, recursive ),
	WatcherImpl( fw ),
	DirWatch( NULL ),
	ReportCrossDirectoryMoves( reportCrossDirectoryMoves ) {
	FileSystem::dirAddSlashAtEnd( Directory );

	DirWatch = new DirWatcherGeneric( NULL, this, directory, recursive, false );

	DirWatch->addChildren( false );
}

WatcherGeneric::~WatcherGeneric() {
	efSAFE_DELETE( DirWatch );
}

void WatcherGeneric::watch() {
	if ( SharedActionBatch ) {
		mCollectActions = true;
		DirWatch->watch();
		mCollectActions = false;
		return;
	}
	// Recursive scans must finish updating the complete watcher tree before callbacks are
	// delivered. A listener may immediately mutate a directory after receiving an event.
	mCollectActions = Recursive;
	if ( mCollectActions )
		mActionBatch.clear();

	DirWatch->watch();

	if ( mCollectActions ) {
		mActionBatch.dispatch( Listener, ReportCrossDirectoryMoves && FileInfo::inodeSupported() );
		mCollectActions = false;
	}
}

void WatcherGeneric::watchDir( std::string dir ) {
	if ( ReportCrossDirectoryMoves && Recursive )
		watch();
	else
		DirWatch->watchDir( dir );
}

bool WatcherGeneric::snapshotHasAny( const std::vector<FileIdentity>& identities ) const {
	return DirWatch->snapshotHasAny( identities );
}

bool WatcherGeneric::collectTree( const std::string& directory,
								  std::vector<const FileInfo*>* entries ) {
	DirWatcherGeneric* tree = DirWatch->findTree( directory );
	if ( NULL == tree )
		return false;
	if ( NULL != entries )
		tree->collectEntries( *entries );
	return true;
}

void WatcherGeneric::takeSnapshots( std::vector<FileInfoList>& lists ) {
	DirWatch->takeSnapshots( lists );
}

void WatcherGeneric::gaveUpTree( const FileInfo& directory ) {
	if ( mCollectActions && NULL != SharedActionBatch )
		SharedActionBatch->addSourceTree( directory, {} );
}

void WatcherGeneric::arrivedUnwatched( const std::string& path ) {
	mUnwatchedArrivals.insert( path );
}

bool WatcherGeneric::leftUnwatched( const std::string& path ) {
	if ( mUnwatchedArrivals.erase( path ) == 0 )
		return false;
	if ( mCollectActions )
		( SharedActionBatch ? SharedActionBatch : &mActionBatch )->markUntracked();
	return true;
}

bool WatcherGeneric::pathInWatches( std::string path ) {
	return DirWatch->pathInWatches( path );
}

void WatcherGeneric::moveDirectory( const std::string& directory ) {
	Directory = directory;
	FileSystem::dirAddSlashAtEnd( Directory );
	DirWatch->resetDirectory( Directory );
}

void WatcherGeneric::retire() {
	Watcher::retire();
	mActionBatch.cancel();
}

void WatcherGeneric::handleAction( const std::string& directory, const std::string& filename,
								   Action action, const std::string& oldFilename,
								   const FileInfo& fileInfo ) {
	if ( Retired )
		return;
	// A kqueue fallback watch reports with its registration's ID, which addWatch() returned.
	const WatchID id = SharedActionOwner ? SharedActionOwner->ID : ID;
	if ( mCollectActions ) {
		FileActionBatch* batch = SharedActionBatch ? SharedActionBatch : &mActionBatch;
		batch->add( id, directory, filename, action, oldFilename, fileInfo,
					SharedActionBatch ? Listener : NULL,
					SharedActionBatch ? ( SharedActionOwner ? SharedActionOwner : this ) : NULL );
	} else {
		Listener->handleFileAction( id, directory, filename, action, oldFilename );
	}
}

} // namespace efsw
