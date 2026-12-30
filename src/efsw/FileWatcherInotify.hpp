#ifndef EFSW_FILEWATCHERLINUX_HPP
#define EFSW_FILEWATCHERLINUX_HPP

#include <efsw/FileWatcherImpl.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_INOTIFY

#include <cstdint>
#include <efsw/WatcherInotify.hpp>
#include <unordered_map>
#include <vector>

namespace efsw {

/// Implementation for Linux based on inotify.
/// @class FileWatcherInotify
class FileWatcherInotify : public FileWatcherImpl {
  public:
	/// type for a map from WatchID to WatchStruct pointer
	typedef std::unordered_map<WatchID, WatcherInotify*> WatchMap;
	typedef std::unordered_map<int, std::vector<WatcherInotify*>> NativeWatchMap;

	FileWatcherInotify( FileWatcher* parent );

	virtual ~FileWatcherInotify();

	/// Add a directory watch
	/// On error returns WatchID with Error type.
	WatchID addWatch( const std::string& directory, FileWatchListener* watcher, bool recursive,
					  const std::vector<WatcherOption>& options ) override;

	/// Remove a directory watch. This is a brute force lazy search O(nlogn).
	void removeWatch( const std::string& directory ) override;

	/// Remove a directory watch. This is a map lookup O(logn).
	void removeWatch( WatchID watchid ) override;

	/// Updates the watcher. Must be called often.
	void watch() override;

	/// Handles the action
	void handleAction( Watcher* watch, const std::string& filename, unsigned long action,
					   const std::string& oldFilename = "" ) override;

	/// @return Returns a list of the directories that are being watched
	std::vector<std::string> directories() override;

  protected:
	/// The event queue overflowed and events were lost: tells every registration once.
	void reportOverflow();

	/// Lists a directory whose native watch was just installed, or relocated. Virtual so that
	/// tests can move the directory between the two.
	virtual FileInfoList listDirectory( const std::string& directory );

	/// Logical watches by native inotify descriptor. A native descriptor watches one physical
	/// directory, and normally has one owner. It has several owners when registrations overlap
	/// after a topology change, for example when a directory holding an explicit registration
	/// is moved into a recursive one: inotify returns the existing descriptor for an inode that
	/// is already watched, so both registrations must share it. Events of a descriptor are
	/// delivered to each owner, and the descriptor is removed with its last owner.
	NativeWatchMap mWatches;

	/// User added watches, by WatchID
	WatchMap mRealWatches;

	/// Logical watches by directory, one entry per owner
	std::unordered_multimap<std::string, WatcherInotify*> mWatchesRef;

	/// inotify file descriptor
	int mFD;

	Thread* mThread;

	Mutex mWatchesLock;
	Mutex mRealWatchesLock;
	Mutex mInitLock;
	std::vector<WatcherInotify*> mDeletedWatches;

	WatchID addWatch( const std::string& directory, FileWatchListener* watcher, bool recursive,
					  bool syntheticEvents, bool reportCrossDirectoryMoves,
					  WatcherInotify* parent = NULL, bool fromInternalEvent = false );

	bool pathInWatches( const std::string& path ) override;

  private:
	/// @return Returns true if child is a strict descendant directory of parent.
	/// Equality is not considered "inside" so callers can distinguish exact
	/// duplicates from strict descendants.
	static bool isDirectoryInside( const std::string& child, const std::string& parent );

	/// Returns a canonical, slash-terminated path when the directory can be
	/// resolved, and a slash-terminated lexical path otherwise.
	static std::string directoryComparisonPath( const std::string& directory );

	/// Returns FileRepeated for an exact duplicate, FileOverlapping for an
	/// unsupported recursive overlap, or NoError when registration is safe.
	/// Read-only, does not modify any state.
	Errors::Error getWatchConflict( const std::string& directory, bool recursive );

	void run();

	/// Reports a move between two watches as Moved; mask is the event's, for its IN_ISDIR bit.
	void emitCrossDirectoryMove( Watcher* src, const std::string& srcFile, Watcher* dst,
								 const std::string& dstFile, uint32_t mask );

	/// Reports a directory moved between two registered roots as one Moved event. The source
	/// registration's watches of the moved subtree are handed over to a recursive destination,
	/// or removed for a non-recursive one. Other registrations inside the subtree keep their
	/// native watches, which a recursive destination then shares.
	/// @return false, doing nothing, when either registration was removed: the caller then
	/// reports the move as unpaired.
	bool moveDirectoryBetweenRoots( WatcherInotify* src, const std::string& srcFile,
									WatcherInotify* dst, const std::string& dstFile );

	/// Adds a logical watch to mWatches and mWatchesRef. mWatchesLock must be held.
	void registerWatchLocked( WatcherInotify* watch );

	/// Moves a logical watch under another parent watch, or none. mWatchesLock must be held.
	void setParentLocked( WatcherInotify* watch, WatcherInotify* parent );

	/// Removes the mWatchesRef entry of a logical watch. mWatchesLock must be held.
	void unindexWatchLocked( WatcherInotify* watch );

	/// Unregisters a logical watch, and every watch of its tree when it is a recursive root.
	/// The native descriptor is removed with its last owner. mWatchesLock must be held.
	void removeWatchLocked( WatcherInotify* watch, bool skipInotifyRemove = false );

	/// Unregisters one logical watch, without its descendants. The native descriptor is removed
	/// with its last owner, and the watch is deleted after the current event batch.
	/// mWatchesLock must be held.
	void unregisterWatchLocked( WatcherInotify* watch, bool skipInotifyRemove );

	/// @return The watch of the registration for the directory, or NULL. mWatchesLock must be
	/// held.
	WatcherInotify* findWatchLocked( const std::string& directory, WatchID registration );

	/// Copies the current owners of a native descriptor. mWatchesLock must be held.
	void ownersLocked( int wd, std::vector<WatcherInotify*>& owners ) const;

	/// A watched directory moved: every logical watch at or below oldPath, whatever its
	/// registration, now lives below newPath. Not the roots and link targets added after the move
	/// being handled, to a directory that took oldPath, nor the watches below them. mWatchesLock
	/// must be held.
	void renameWatchedDirectoriesLocked( const std::string& oldPath, const std::string& newPath );

	/// A watched directory was moved. Its parent's watch tells where, but a root and the target of
	/// a followed link may have none, and inotify does not tell: it is looked for next to its old
	/// path, and where a watch saw a directory arrive last. If it is not there, the registration
	/// of the root ends, or the target is not watched anymore. So it goes for the roots and targets
	/// inside it, and their listeners are told.
	void unwatchedMove( WatcherInotify* moved );

	/// @return Whether the registration was not removed, nor ended.
	bool isRegistered( WatchID registration );

	/// @return The path of a directory that is not at its watch's anymore, or an empty string.
	std::string findMoved( const WatcherInotify* watch );

	/// The bytes read from the inotify descriptor. Changed with the read, under mReadLock, so that
	/// queueEnd() counts each byte once.
	uint64_t mRead{ 0 };
	Mutex mReadLock;

	/// @return The position of the next event to be queued, in the stream of everything read.
	uint64_t queueEnd();

	/// The position of the event being handled. Only used by the event thread.
	uint64_t mCurrentEvent{ 0 };

	/// The path of the last directory that arrived in a watched one. Only used by the event thread.
	std::string mLastArrival;

	/// Installs recursive coverage of a directory that arrived in a watched one.
	/// @param arrived The directory's name in watch, when an event reported it: if it no longer
	/// exists, it is kept pending until its parent is relocated.
	void checkForNewWatcher( Watcher* watch, std::string fpath, const std::string* arrived = NULL );

	/// The directories that had moved on when their arrival was handled, by their parent's watch:
	/// a later event that relocates the parent, in this batch or another, brings them back.
	/// Dropped when the parent reports them deleted or moved away, or when the parent's watch is
	/// deleted. An empty name stands for the watch's own children, when its listing found it
	/// gone. Only used by the event thread.
	std::unordered_multimap<WatcherInotify*, std::string> mPendingCoverage;
	/// The watches of followed symbolic links, by the link's name in their parent's directory:
	/// they watch the target at its own path, which is not below the link's, so that a Delete
	/// or a move of the link finds them by name. Changed under mWatchesLock.
	std::unordered_map<WatcherInotify*, std::string> mFollowedLinks;
	/// Follows a followed link's rename or move to the watch's directory: within the
	/// registration its watch changes parent and name; from another, the old one is removed,
	/// unless that registration watches the destination too, and this registration follows the
	/// link again.
	void moveFollowedLink( WatcherInotify* watch, const std::string& filename,
						   const std::string& oldFilename );

	/// The watch of the followed link with the name in the parent's directory, or NULL.
	/// mWatchesLock must be held.
	WatcherInotify* followedLinkLocked( WatcherInotify* parent, const std::string& name );

	/// The other links of a registration to a followed link's target, by the target's path:
	/// the watch of the link's directory, and the link's name in it. A target has one watch per
	/// registration, of the link followed last, which replaced the watches of those. Checked
	/// when that link goes. Kept by the directory's watch, whose path follows renames, and by
	/// name: updated when the link is renamed, dropped when it is deleted, leaves the
	/// registration, or its directory's watch goes. Changed under mWatchesLock.
	std::unordered_multimap<std::string, std::pair<WatcherInotify*, std::string>> mOtherLinks;

	/// An entry of a directory renamed, moved to another directory, or deleted (newParent
	/// NULL): the other link it may be follows it, within its registration, or is dropped.
	/// mWatchesLock must be held.
	void moveOtherLinkLocked( WatcherInotify* oldParent, const std::string& oldName,
							  WatcherInotify* newParent, const std::string& newName );

	/// A followed link goes: its watch moves to another link of its registration to the same
	/// target, if one is left, so that the target is still watched. mWatchesLock must be held.
	/// @param leaving A watch being removed with the link inside it: links inside it are not
	/// left.
	/// @return Whether it moved; if not, the caller removes it.
	bool handOverFollowedLinkLocked( WatcherInotify* link, const WatcherInotify* leaving = NULL );

	/// The watches with pending directories that renameWatchedDirectoriesLocked() relocated.
	std::vector<WatcherInotify*> mRelocated;
	/// Installs the coverage of the pending directories of the relocated watches that exist
	/// where their parents are now. mWatchesLock must not be held.
	void coverRelocated();

	/// Calls the listener of a watch, unless the watch was removed. mInitLock must be held:
	/// removeWatch() takes it, so a registration cannot be removed, and its listener destroyed,
	/// between the check and the call. Checked before each call, since a listener may remove
	/// its own registration between two events of one action.
	void notify( Watcher* watch, const std::string& filename, Action action,
				 const std::string& oldFilename = "" );

	/// @return The watch of the registration for the parent directory of dir, or NULL.
	Watcher* watcherContainsDirectory( std::string dir, WatchID registration );
};

} // namespace efsw

#endif

#endif
