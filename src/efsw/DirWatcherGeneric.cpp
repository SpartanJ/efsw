#include <efsw/Debug.hpp>
#include <efsw/DirWatcherGeneric.hpp>
#include <efsw/FileSystem.hpp>
#include <efsw/String.hpp>

namespace efsw {

DirWatcherGeneric::DirWatcherGeneric( DirWatcherGeneric* parent, WatcherGeneric* ws,
									  const std::string& directory, bool recursive,
									  bool reportNewFiles ) :
	Parent( parent ), Watch( ws ), Recursive( recursive ), Deleted( false ) {
	resetDirectory( directory );

	if ( !reportNewFiles ) {
		DirSnap.scan();
	} else {
		DirectorySnapshotDiff Diff = DirSnap.scan();

		if ( Diff.changed() ) {
			FileInfoList::iterator it;

			DiffIterator( FilesCreated ) {
				handleAction( ( *it ).Filepath, Actions::Add, "", *it );
			}
		}
	}
}

DirWatcherGeneric::~DirWatcherGeneric() {
	// Found gone by its parent: what it had went with it, even when another directory took its
	// name since. The files first, then the directories.
	if ( Deleted ) {
		for ( const FileInfo& entry : DirSnap.Files )
			if ( !entry.isDirectory() )
				handleAction( entry.Filepath, Actions::Delete, "", entry );
		for ( const FileInfo& entry : DirSnap.Files ) {
			if ( !entry.isDirectory() )
				continue;
			handleAction( entry.Filepath, Actions::Delete, "", entry );
			if ( !UnwatchedArrivals.empty() &&
				 UnwatchedArrivals.count( FileSystem::fileNameFromPath( entry.Filepath ) ) )
				Watch->leftUnwatched();
		}
	}

	DirWatchMap::iterator it = Directories.begin();

	for ( ; it != Directories.end(); ++it ) {
		// A followed link gone with this directory keeps what its target still holds.
		if ( Deleted && it->second->FollowedLink && keepLinkTarget( it->second ) )
			continue;

		if ( Deleted ) {
			/// If the directory was deleted, mark the flag for file deletion
			it->second->Deleted = true;
		}

		efSAFE_DELETE( it->second );
	}
}

bool DirWatcherGeneric::keepLinkTarget( DirWatcherGeneric* link ) {
	std::string target( link->DirSnap.DirectoryInfo.Filepath );
	FileSystem::dirAddSlashAtEnd( target );
	// Another link of the watch to its target may still be there.
	DirWatcherGeneric* root = this;
	while ( NULL != root->Parent )
		root = root->Parent;
	if ( root->adoptLink( link, target ) )
		return true;
	// Only the link is gone while its target is still the directory it watched: what the target
	// holds is still there, and is no longer watched.
	FileInfo now( target );
	if ( now.isDirectory() && now.sameInode( link->DirSnap.DirectoryInfo ) ) {
		efSAFE_DELETE( link );
		return true;
	}
	return false;
}

void DirWatcherGeneric::resetDirectory( std::string directory ) {
	std::string dir( directory );

	/// Is this a recursive watch?
	if ( Watch->Directory != directory ) {
		if ( !( directory.size() &&
				( directory.at( 0 ) == FileSystem::getOSSlash() ||
				  directory.at( directory.size() - 1 ) == FileSystem::getOSSlash() ) ) ) {
			/// Get the real directory
			if ( NULL != Parent ) {
				std::string parentPath( Parent->DirSnap.DirectoryInfo.Filepath );
				FileSystem::dirAddSlashAtEnd( parentPath );
				FileSystem::dirAddSlashAtEnd( directory );

				dir = parentPath + directory;
			} else {
				efDEBUG( "resetDirectory(): Parent is NULL. Fatal error." );
			}
		}
	}

	DirSnap.setDirectoryInfo( dir );

	for ( auto& child : Directories ) {
		if ( child.second->FollowedLink ) {
			std::string target( child.second->DirSnap.DirectoryInfo.Filepath );
			FileSystem::dirAddSlashAtEnd( target );
			child.second->resetDirectory( target );
		} else {
			child.second->resetDirectory( child.first );
		}
	}
}

void DirWatcherGeneric::handleAction( const std::string& filename, unsigned long action,
									  const std::string& oldFilename, const FileInfo& fileInfo ) {
	Watch->handleAction( DirSnap.DirectoryInfo.Filepath, FileSystem::fileNameFromPath( filename ),
						 (Action)action, oldFilename, fileInfo );
}

void DirWatcherGeneric::addChildren( bool reportNewFiles ) {
	if ( Recursive ) {
		/// Create the subdirectories watchers
		std::string dir;

		for ( const auto& file : DirSnap.Files ) {
			if ( file.isDirectory() && file.isReadable() &&
				 !FileSystem::isRemoteFS( file.Filepath ) ) {
				/// Check if the directory is a symbolic link
				std::string curPath;
				std::string link( FileSystem::getLinkRealPath( file.Filepath, curPath ) );

				// By its name, as the scans find it gone; a followed link is watched at its target.
				const std::string name = FileSystem::fileNameFromPath( file.Filepath );
				dir = name;

				if ( "" != link ) {
					/// Avoid adding symlinks directories if it's now enabled
					if ( !Watch->WatcherImpl->mFileWatcher->followSymlinks() ) {
						continue;
					}

					/// If it's a symlink check if the realpath exists as a watcher, or
					/// if the path is outside the current dir
					if ( Watch->WatcherImpl->pathInWatches( link ) ||
						 Watch->pathInWatches( link ) ||
						 !Watch->WatcherImpl->linkAllowed( curPath, link ) ) {
						continue;
					} else {
						dir = link;
					}
				} else {
					if ( Watch->pathInWatches( dir ) || Watch->WatcherImpl->pathInWatches( dir ) ) {
						continue;
					}
				}

				if ( reportNewFiles ) {
					handleAction( name, Actions::Add, "", file );
				}

				DirWatcherGeneric* child =
					new DirWatcherGeneric( this, Watch, dir, Recursive, reportNewFiles );
				child->FollowedLink = "" != link;
				Directories[name] = child;

				child->addChildren( reportNewFiles );
			}
		}
	}
}

void DirWatcherGeneric::watch( bool reportOwnChange ) {
	const bool parentResolvesDirectory = NULL != Parent || NULL != Watch->SharedActionOwner;
	DirectorySnapshotDiff Diff = DirSnap.scan( parentResolvesDirectory );
	// A parent may not have processed its rename yet, even when a fallback's root scan
	// succeeded before the move. Keep every missing subtree until its generic or native
	// parent relocates it or reports its removal, rather than emptying its old snapshots.
	// The scan reports its path checks, so no extra lookup is needed here.
	if ( parentResolvesDirectory && Diff.DirMissing )
		return;

	if ( reportOwnChange && Diff.DirChanged && NULL != Parent ) {
		Watch->handleAction( FileSystem::pathRemoveFileName( DirSnap.DirectoryInfo.Filepath ),
							 FileSystem::fileNameFromPath( DirSnap.DirectoryInfo.Filepath ),
							 Actions::Modified, "", DirSnap.DirectoryInfo );
	}

	if ( Diff.changed() ) {
		FileInfoList::iterator it;
		MovedList::iterator mit;

		/// Files
		DiffIterator( FilesCreated ) {
			handleAction( ( *it ).Filepath, Actions::Add, "", *it );
		}

		DiffIterator( FilesModified ) {
			handleAction( ( *it ).Filepath, Actions::Modified, "", *it );
		}

		DiffIterator( FilesDeleted ) {
			handleAction( ( *it ).Filepath, Actions::Delete, "", *it );
		}

		DiffMovedIterator( FilesMoved ) {
			handleAction( ( *mit ).second.Filepath, Actions::Moved, ( *mit ).first,
						  ( *mit ).second );
		}

		/// Directories
		DiffIterator( DirsCreated ) {
			createDirectory( *it );
		}

		DiffIterator( DirsModified ) {
			handleAction( ( *it ).Filepath, Actions::Modified, "", *it );
		}

		DiffIterator( DirsDeleted ) {
			handleAction( ( *it ).Filepath, Actions::Delete, "", *it );
			std::string name( ( *it ).Filepath );
			FileSystem::dirRemoveSlashAtEnd( name );
			name = FileSystem::fileNameFromPath( name );
			if ( Directories.count( name ) )
				Watch->gaveUpTree( *it );
			else if ( UnwatchedArrivals.erase( name ) > 0 )
				Watch->leftUnwatched();
			removeDirectory( ( *it ).Filepath );
		}

		DiffMovedIterator( DirsMoved ) {
			const bool watched = moveDirectory( ( *mit ).first, ( *mit ).second.Filepath );
			handleAction( ( *mit ).second.Filepath, Actions::Moved, ( *mit ).first,
						  ( *mit ).second );
			// Renamed after the scan that found it, before it was watched: watch it now, or
			// what happens inside it is never reported.
			if ( !watched && Recursive ) {
				std::string old( ( *mit ).first );
				FileSystem::dirRemoveSlashAtEnd( old );
				if ( UnwatchedArrivals.erase( FileSystem::fileNameFromPath( old ) ) > 0 )
					Watch->leftUnwatched();
				createDirectory( ( *mit ).second, false );
			}
		}
	}

	/// Process the subdirectories looking for changes
	for ( DirWatchMap::iterator dit = Directories.begin(); dit != Directories.end(); ++dit ) {
		/// Just watch
		dit->second->watch();
	}
}

void DirWatcherGeneric::watchDir( std::string& dir ) {
	DirWatcherGeneric* watcher = Watch->WatcherImpl->mFileWatcher->allowOutOfScopeLinks()
									 ? findDirWatcher( dir )
									 : findDirWatcherFast( dir );

	if ( NULL != watcher ) {
		watcher->watch( true );
	}
}

DirWatcherGeneric* DirWatcherGeneric::findDirWatcherFast( std::string dir ) {
	// remove the common base ( dir should always start with the same base as the watcher )
	efASSERT( !dir.empty() );
	efASSERT( dir.size() >= DirSnap.DirectoryInfo.Filepath.size() );
	efASSERT( DirSnap.DirectoryInfo.Filepath ==
			  dir.substr( 0, DirSnap.DirectoryInfo.Filepath.size() ) );

	if ( dir.size() >= DirSnap.DirectoryInfo.Filepath.size() ) {
		dir = dir.substr( DirSnap.DirectoryInfo.Filepath.size() - 1 );
	}

	if ( dir.size() == 1 ) {
		efASSERT( dir[0] == FileSystem::getOSSlash() );
		return this;
	}

	size_t level = 0;
	std::vector<std::string> dirv = String::split( dir, FileSystem::getOSSlash(), false );

	DirWatcherGeneric* watcher = this;

	while ( level < dirv.size() ) {
		// search the dir level in the current watcher
		DirWatchMap::iterator it = watcher->Directories.find( dirv[level] );

		// found? continue with the next level
		if ( it != watcher->Directories.end() ) {
			watcher = it->second;

			level++;
		} else {
			// couldn't found the folder level?
			// directory not watched
			return NULL;
		}
	}

	return watcher;
}

DirWatcherGeneric* DirWatcherGeneric::findDirWatcher( std::string dir ) {
	if ( DirSnap.DirectoryInfo.Filepath == dir ) {
		return this;
	} else {
		DirWatcherGeneric* watcher = NULL;

		for ( DirWatchMap::iterator it = Directories.begin(); it != Directories.end(); ++it ) {
			watcher = it->second->findDirWatcher( dir );

			if ( NULL != watcher ) {
				return watcher;
			}
		}
	}

	return NULL;
}

DirWatcherGeneric* DirWatcherGeneric::createDirectory( const FileInfo& arrival,
													   bool reportArrival ) {
	std::string newdir( arrival.Filepath );
	FileSystem::dirRemoveSlashAtEnd( newdir );
	newdir = FileSystem::fileNameFromPath( newdir );

	DirWatcherGeneric* dw = NULL;

	/// Check if the directory is a symbolic link
	std::string parentPath( DirSnap.DirectoryInfo.Filepath );
	FileSystem::dirAddSlashAtEnd( parentPath );
	std::string dir( parentPath + newdir );

	FileSystem::dirAddSlashAtEnd( dir );

	FileInfo fi( dir );

	if ( !fi.isDirectory() ) {
		// The scan already saved this arrival. Even if it disappeared before discovery,
		// report its Add: the next scan will report its Delete from that saved snapshot.
		if ( reportArrival )
			handleAction( newdir, Actions::Add, "", arrival );
		if ( Recursive )
			UnwatchedArrivals.insert( newdir );
		return NULL;
	}

	if ( !fi.isReadable() || FileSystem::isRemoteFS( dir ) ) {
		return NULL;
	}

	std::string curPath;
	std::string link( FileSystem::getLinkRealPath( dir, curPath ) );
	bool skip = false;

	if ( "" != link ) {
		/// Avoid adding symlinks directories if it's now enabled
		if ( !Watch->WatcherImpl->mFileWatcher->followSymlinks() ) {
			skip = true;
		}

		/// If it's a symlink check if the realpath exists as a watcher, or
		/// if the path is outside the current dir
		if ( Watch->WatcherImpl->pathInWatches( link ) || Watch->pathInWatches( link ) ||
			 !Watch->WatcherImpl->linkAllowed( curPath, link ) ) {
			skip = true;
		} else {
			dir = link;
		}
	} else {
		if ( Watch->pathInWatches( dir ) || Watch->WatcherImpl->pathInWatches( dir ) ) {
			skip = true;
		}
	}

	if ( !skip ) {
		if ( reportArrival )
			handleAction( newdir, Actions::Add, "", fi );

		// A non-recursive watch reports the directory as one of its entries, but does not
		// watch inside it.
		if ( !Recursive )
			return NULL;

		/// Creates the new directory watcher of the subfolder and check for new files
		dw = new DirWatcherGeneric( this, Watch, dir, Recursive );
		dw->FollowedLink = "" != link;

		dw->addChildren();

		dw->watch();

		/// Add it to the list of directories
		Directories[newdir] = dw;
	}

	return dw;
}

void DirWatcherGeneric::removeDirectory( std::string dir ) {
	FileSystem::dirRemoveSlashAtEnd( dir );
	dir = FileSystem::fileNameFromPath( dir );

	DirWatcherGeneric* dw = NULL;
	DirWatchMap::iterator dit;

	/// Folder deleted

	/// Search the folder, it should exists
	dit = Directories.find( dir );

	if ( dit != Directories.end() ) {
		dw = dit->second;

		/// Remove the directory from the map
		Directories.erase( dit );

		if ( dw->FollowedLink && keepLinkTarget( dw ) )
			return;

		/// Flag it as deleted so it fire the event for every file inside deleted
		dw->Deleted = true;

		/// Delete the DirWatcherGeneric
		efSAFE_DELETE( dw );
	}
}

bool DirWatcherGeneric::adoptLink( DirWatcherGeneric* link, const std::string& target ) {
	for ( const FileInfo& entry : DirSnap.Files ) {
		if ( !entry.isDirectory() )
			continue;
		const std::string name( FileSystem::fileNameFromPath( entry.Filepath ) );
		if ( Directories.count( name ) )
			continue;
		std::string curPath;
		std::string resolved( FileSystem::getLinkRealPath( entry.Filepath, curPath ) );
		if ( resolved.empty() )
			continue;
		FileSystem::dirAddSlashAtEnd( resolved );
		if ( resolved != target || !Watch->WatcherImpl->linkAllowed( curPath, resolved ) )
			continue;
		link->Parent = this;
		Directories[name] = link;
		return true;
	}
	for ( auto& child : Directories ) {
		if ( child.second != link && child.second->adoptLink( link, target ) )
			return true;
	}
	return false;
}

bool DirWatcherGeneric::moveDirectory( std::string oldDir, std::string newDir ) {
	FileSystem::dirRemoveSlashAtEnd( oldDir );
	oldDir = FileSystem::fileNameFromPath( oldDir );

	FileSystem::dirRemoveSlashAtEnd( newDir );
	newDir = FileSystem::fileNameFromPath( newDir );

	DirWatcherGeneric* dw = NULL;
	DirWatchMap::iterator dit;

	/// Directory existed?
	dit = Directories.find( oldDir );

	if ( dit != Directories.end() ) {
		dw = dit->second;

		/// Remove the directory from the map
		Directories.erase( dit->first );

		Directories[newDir] = dw;

		// A followed link renamed: its watcher keeps the target's path.
		if ( !dw->FollowedLink )
			dw->resetDirectory( newDir );
		return true;
	}
	return false;
}

DirWatcherGeneric* DirWatcherGeneric::findTree( const std::string& directory ) {
	const std::string& own = DirSnap.DirectoryInfo.Filepath;
	auto length = []( const std::string& path ) {
		return !path.empty() && path.back() == FileSystem::getOSSlash() ? path.size() - 1
																		: path.size();
	};
	const size_t ownLength = length( own );
	const size_t wantedLength = length( directory );
	if ( wantedLength < ownLength || 0 != directory.compare( 0, ownLength, own, 0, ownLength ) )
		return NULL;
	if ( wantedLength == ownLength )
		return this;
	if ( directory[ownLength] != FileSystem::getOSSlash() )
		return NULL;
	for ( auto& child : Directories ) {
		DirWatcherGeneric* found = child.second->findTree( directory );
		if ( NULL != found )
			return found;
	}
	return NULL;
}

void DirWatcherGeneric::collectEntries( std::vector<const FileInfo*>& entries ) const {
	for ( const FileInfo& entry : DirSnap.Files )
		entries.push_back( &entry );
	for ( const auto& child : Directories )
		child.second->collectEntries( entries );
}

void DirWatcherGeneric::takeSnapshots( std::vector<FileInfoList>& lists ) {
	lists.push_back( std::move( DirSnap.Files ) );
	for ( auto& child : Directories )
		child.second->takeSnapshots( lists );
}

bool DirWatcherGeneric::snapshotHasAny( const std::vector<FileIdentity>& identities ) const {
	if ( DirSnap.hasAny( identities ) )
		return true;
	for ( const auto& directory : Directories ) {
		if ( directory.second->snapshotHasAny( identities ) )
			return true;
	}
	return false;
}

bool DirWatcherGeneric::pathInWatches( std::string path ) {
	if ( DirSnap.DirectoryInfo.Filepath == path ) {
		return true;
	}

	for ( DirWatchMap::iterator it = Directories.begin(); it != Directories.end(); ++it ) {
		if ( it->second->pathInWatches( path ) ) {
			return true;
		}
	}

	return false;
}

} // namespace efsw
