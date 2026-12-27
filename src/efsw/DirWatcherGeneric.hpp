#ifndef EFSW_DIRWATCHERGENERIC_HPP
#define EFSW_DIRWATCHERGENERIC_HPP

#include <efsw/DirectorySnapshot.hpp>
#include <efsw/FileInfo.hpp>
#include <efsw/WatcherGeneric.hpp>
#include <map>
#include <set>

namespace efsw {

class DirWatcherGeneric {
  public:
	typedef std::map<std::string, DirWatcherGeneric*> DirWatchMap;

	DirWatcherGeneric* Parent;
	WatcherGeneric* Watch;
	DirectorySnapshot DirSnap;
	DirWatchMap Directories;
	bool Recursive;
	/// Watches the target of a followed symbolic link, at the target's path: renaming the
	/// directories above the link does not change it.
	bool FollowedLink{ false };

	DirWatcherGeneric( DirWatcherGeneric* parent, WatcherGeneric* ws, const std::string& directory,
					   bool recursive, bool reportNewFiles = false );

	~DirWatcherGeneric();

	void watch( bool reportOwnChange = false );

	void watchDir( std::string& dir );

	static bool isDir( const std::string& directory );

	bool pathInWatches( std::string path );

	/// @return True when the snapshot of this directory or a watched subdirectory lists a file
	/// with one of the identities.
	bool snapshotHasAny( const std::vector<FileIdentity>& identities ) const;

	void addChildren( bool reportNewFiles = true );

	DirWatcherGeneric* findDirWatcher( std::string dir );

	/// @return The watcher of the directory, this one or one below it, or NULL.
	DirWatcherGeneric* findTree( const std::string& directory );

	/// Appends the entries of the snapshots of this directory and those below it.
	void collectEntries( std::vector<const FileInfo*>& entries ) const;

	/// Moves the snapshot lists of this directory and those below it into lists.
	void takeSnapshots( std::vector<FileInfoList>& lists );

	DirWatcherGeneric* findDirWatcherFast( std::string dir );

	/// Sets the directory, after it moved, and the directories of the tree below it.
	void resetDirectory( std::string directory );

  protected:
	bool Deleted;

	/// The names of the directories reported added that were gone before they could be
	/// watched, renamed or deleted, until the scans report where they went. Kept with the
	/// directory, they follow its renames and go with it. Empty but for that race.
	std::set<std::string> UnwatchedArrivals;

	/// Watches a directory that arrived. Its Add is reported unless reportArrival is false: a
	/// directory renamed before it was watched, which the rename reports.
	DirWatcherGeneric* createDirectory( const FileInfo& arrival, bool reportArrival = true );

	void removeDirectory( std::string dir );

	/// A link of this tree to the directory the watcher of a removed link watches, without a
	/// watcher of its own, takes the watcher over: the target stays watched through it.
	/// @return Whether one did.
	bool adoptLink( DirWatcherGeneric* link, const std::string& target );

	/// A followed link gone, taken by another link to its target or deleted when its target is
	/// intact. False when its target is gone too, with the link's watcher left to the caller.
	bool keepLinkTarget( DirWatcherGeneric* link );

	/// @return Whether the directory had a watcher, now at its new name.
	bool moveDirectory( std::string oldDir, std::string newDir );

	void handleAction( const std::string& filename, unsigned long action,
					   const std::string& oldFilename, const FileInfo& fileInfo );
};

} // namespace efsw

#endif
