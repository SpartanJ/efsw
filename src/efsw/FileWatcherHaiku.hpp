#ifndef EFSW_FILEWATCHERHAIKU_HPP
#define EFSW_FILEWATCHERHAIKU_HPP

#include <efsw/FileWatcherImpl.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_HAIKU

#include <efsw/FileInfo.hpp>
#include <efsw/RetiringWatches.hpp>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace efsw {

class WatcherGeneric;

/// Implementation for Haiku based on its node monitor.
///
/// Every covered directory has a node monitor, and every volume holding one a monitor of the stat
/// changes of its files. A thread only queues their messages; the event thread replays them, in
/// order, over a tree of the covered directories of each registration.
///
/// The messages identify directories and files by node, and a move is a single message. So
/// directories are listed by node too, and it does not matter whether they were moved meanwhile.
/// A listing may still be ahead of the queued messages: these are applied anyway, and lead to
/// the same tree in the end.
///
/// A directory that cannot be monitored, as when the process has no node monitors left, is polled
/// with all below it by a generic watch, on the event thread too.
/// @class FileWatcherHaiku
class FileWatcherHaiku : public FileWatcherImpl {
  public:
	FileWatcherHaiku( FileWatcher* parent, unsigned int pollingFreq );

	virtual ~FileWatcherHaiku();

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

	/// Unused: the event thread handles the messages.
	void handleAction( Watcher* watch, const std::string& filename, unsigned long action,
					   const std::string& oldFilename = "" ) override;

	/// @return Returns a list of the directories that are being watched
	std::vector<std::string> directories() override;

  protected:
	/// Called by the thread that reads the port, before it queues each message. Virtual so that
	/// tests can hold it, with the next messages still in the port.
	virtual void messageRead() {}

	struct IdentityHash {
		size_t operator()( const FileIdentity& id ) const {
			return std::hash<Uint64>()( id.second * 31 + id.first );
		}
	};

	struct Registration;
	struct Directory;

	struct Entry {
		FileIdentity Node;
		bool IsDirectory;
		/// A link to be followed, whose target depends on where it is.
		bool RelativeLink;
		/// The covered directory it is, or that it links to.
		Directory* Covered;
	};

	/// A directory covered for a registration, which has one per node at most.
	struct Directory {
		Registration* Owner;
		FileIdentity Node;
		/// NULL for the root of the registration and for the targets of followed links outside
		/// of it, whose path is FixedPath.
		Directory* Parent;
		std::string Name;
		std::string FixedPath;
		/// The mark queued when FixedPath was found: older moves are not of this directory, but of
		/// one that had the path before.
		unsigned int Since;
		std::unordered_map<std::string, Entry> Entries;
		/// Whether its node is monitored: not anymore once the directory is deleted.
		bool Monitored;
		/// Polls it, when it cannot be monitored. See mPolled.
		WatcherGeneric* Fallback;

		/// @return Its path, with a final separator.
		std::string path() const;
	};

	struct Registration {
		WatchID ID;
		FileWatchListener* Listener;
		bool Recursive;
		bool CrossDirectoryMoves;
		bool Removed;
		/// It follows, or followed, a link: a directory may be reached through several.
		bool HasLinks;
		/// The mark queued before its first monitor: older messages are not for it.
		unsigned int Since;
		Directory* Root;
		/// Stands for the registration in the generic watches of directories inside it.
		std::unique_ptr<Watcher> PollingOwner;
		std::unordered_map<FileIdentity, Directory*, IdentityHash> ByNode;
		std::unordered_set<Directory*> All;
	};

	typedef std::shared_ptr<Registration> RegistrationPtr;

	/// A callback to be made once the trees reflect the message.
	struct Notification {
		RegistrationPtr Target;
		std::string Directory;
		std::string Filename;
		Action What;
		std::string OldFilename;
	};

	/// The port of the node monitor, and the queue it is read into. Hides Haiku's headers.
	struct Monitor;
	struct Message;

	std::unique_ptr<Monitor> mMonitor;
	std::unique_ptr<Thread> mThread;
	/// Protects everything below but mRootPaths. Held around the callbacks, so that no listener
	/// is in use once removeWatch() returns.
	Mutex mInitLock;
	std::map<WatchID, RegistrationPtr> mRegistrations;
	std::unordered_map<FileIdentity, std::vector<Directory*>, IdentityHash> mByNode;
	/// The directory entries of each file.
	typedef std::pair<Directory*, std::string> FileEntry;
	std::unordered_map<FileIdentity, std::vector<FileEntry>, IdentityHash> mFiles;
	typedef std::vector<FileEntry> LinkEntries;
	/// Monitored directories of each volume.
	std::map<Uint64, size_t> mVolumes;
	WatchID mLastWatchID;
	unsigned int mLastMark;
	unsigned int mCurrentMark;
	/// The directories polled. One may have no generic watch for a while: until the queued messages
	/// say where it is.
	std::unordered_set<Directory*> mPolled;
	RetiringWatches mRetiring;
	/// The registrations to tell that some directory could not be read.
	std::vector<RegistrationPtr> mMissed;
	unsigned int mPollingFreq;
	/// Some covered directory has another path since the generic watches were told theirs.
	bool mPathsChanged;
	/// So that directories() does not wait for a callback.
	Mutex mRootPathsLock;
	std::map<WatchID, std::string> mRootPaths;

	bool pathInWatches( const std::string& path ) override;

	Errors::Error getWatchConflict( const std::string& directory, bool recursive ) const;

	void run();

	void process( const Message& message );

	/// Scans the directories polled.
	void poll();

	/// Creates the generic watch of a directory, unless another one has its path now. Virtual so
	/// that tests can have that happen.
	virtual void createFallback( Directory* directory );

	/// @return Whether an entry is a directory that is polled, or has one below.
	bool holdsPolled( const Directory* directory, const std::string& name ) const;

	/// Tells the generic watches the paths of their directories.
	void relocateFallbacks();

	void notify( const std::vector<Notification>& notifications );

	/// Some directory could not be read: its registration is told on the event thread.
	void missed( const Directory* directory );

	void created( const Message& message, std::vector<Notification>& notifications );

	void removed( const Message& message, std::vector<Notification>& notifications );

	void moved( const Message& message, std::vector<Notification>& notifications );

	void changed( const Message& message, std::vector<Notification>& notifications );

	/// The covered directories with that node whose registration wants the current message.
	std::vector<Directory*> covering( const FileIdentity& node ) const;

	RegistrationPtr pointerTo( const Registration* registration ) const;

	/// Covers a directory, and what is below it in a recursive registration.
	Directory* cover( Registration* registration, const FileIdentity& node, Directory* parent,
					  const std::string& name, const std::string& fixedPath );

	/// Reads the entries of a directory just covered. Subdirectories to list too are appended.
	void list( Directory* directory, std::vector<Directory*>& pending );

	/// Sets an entry, replacing the one it has with that name, and covers it if it has to be.
	/// @param pending Where to append the directory covered, to be listed; NULL to list it now.
	void setEntry( Directory* directory, const std::string& name, const FileIdentity& node,
				   bool isDirectory, bool isLink, std::vector<Directory*>* pending );

	/// Queues a mark, for a path found while messages are handled.
	unsigned int markPath();

	/// Covers the target of a link, if it is to be followed.
	void follow( Directory* directory, const std::string& name, Entry& entry,
				 std::vector<Directory*>* pending );

	/// Monitors a directory, or polls it if it cannot be, without listing it.
	Directory* monitor( Registration* registration, const FileIdentity& node, Directory* parent,
						const std::string& name, const std::string& fixedPath );

	/// Lists a directory just monitored, and all below it.
	void listTree( Directory* directory );

	/// Places a covered directory as an entry of another, unless that would close a loop.
	/// @return Whether it did.
	bool attach( Directory* child, Directory* parent, const std::string& name );

	/// Takes an entry out of a directory, without touching what it covers.
	/// @return Whether it had that entry with that node.
	bool takeEntry( Directory* directory, const std::string& name, const FileIdentity& node,
					Entry& entry );

	/// What an entry that is gone covered is not covered anymore, unless another link reaches it.
	void release( Directory* directory, const Entry& entry );

	/// Deletes the covered directories that the root of their registration does not reach.
	void sweep( Registration* registration );

	void destroy( Directory* directory );

	void stopMonitoring( Directory* directory );

	/// A directory moved: roots and link targets inside it have a new path. Not the ones whose
	/// path was found after the move.
	/// @param relocated Where to append those that do.
	void moveFixedPaths( const std::string& oldPath, const std::string& newPath,
						 std::vector<Directory*>& relocated );

	/// A directory moved, from or to one that is not covered: the system is asked for the path of
	/// the roots and link targets that are not in theirs.
	/// @param name The name the directory has now.
	void findFixedPaths( const std::string& name, std::vector<Directory*>& relocated );

	void relocateFixed( const std::function<std::string( const Directory* )>& locate,
						std::vector<Directory*>& relocated );

	/// @return The relative links in a directory and in those inside it.
	LinkEntries relativeLinksBelow( Directory* directory ) const;

	/// Follows relative links to where they lead now, if that is another directory.
	void followAgain( Registration* registration, const LinkEntries& links );

	void removeRegistration( const RegistrationPtr& registration );

	void forgetFile( const FileIdentity& node, Directory* directory, const std::string& name );
};

} // namespace efsw

#endif

#endif
