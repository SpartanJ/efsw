#include "test_util.hpp"
#include "utest.h"

#include <efsw/base.hpp>
#include <efsw/efsw.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_INOTIFY

#include <atomic>
#include <filesystem>
#include <set>
#include <vector>

// The root of a registration is renamed or moved, and nothing watches the directory that holds it.
// inotify keeps watching it, but does not tell its new path.

using namespace efsw_test;

namespace {

struct RootListener : public TestListener {
	efsw::FileWatcher* Watcher{ NULL };
	/// Removed from the callback of missed actions, or of an Add of RemoveOnAdd.
	efsw::WatchID Remove{ 0 };
	std::string RemoveOnAdd;
	/// Watched again from the callback, once a registration ended.
	std::string Again;
	std::atomic<int> Missed{ 0 };
	std::set<std::string> AddedPaths;
	std::atomic<long> Added{ 0 };

	void handleMissedFileActions( efsw::WatchID, const std::string& directory ) override {
		if ( Remove > 0 && RemoveOnAdd.empty() )
			Watcher->removeWatch( Remove );
		if ( !Again.empty() && directory == Again + "/" )
			Added = Watcher->addWatch( Again, this, true );
		std::lock_guard<std::mutex> lock( mtx );
		++Missed;
		cv.notify_one();
	}

	bool waitForMissed( int count ) {
		std::unique_lock<std::mutex> lock( mtx );
		return cv.wait_for( lock, std::chrono::seconds( 3 ), [&] { return Missed == count; } );
	}

	void handleFileAction( efsw::WatchID id, const std::string& directory,
						   const std::string& filename, efsw::Action action,
						   const std::string& oldFilename ) override {
		if ( action == efsw::Actions::Add && filename == RemoveOnAdd )
			Watcher->removeWatch( Remove );
		if ( action == efsw::Actions::Add ) {
			std::lock_guard<std::mutex> lock( mtx );
			AddedPaths.insert( directory + filename );
		}
		TestListener::handleFileAction( id, directory, filename, action, oldFilename );
	}

	bool reported( const std::string& path ) {
		std::lock_guard<std::mutex> lock( mtx );
		return AddedPaths.count( path ) != 0;
	}

	/// Creates a file, and waits for its Add at that same path.
	bool reports( const std::string& directory, const std::string& name ) {
		return createFile( directory + "/" + name, "x" ) &&
			   waitForActions( efsw::Actions::Add, name, 3000 ) &&
			   reported( directory + "/" + name );
	}
};

/// base/root/sub, base/other and base/unwatched.
struct Tree {
	std::string Base{ getTemporaryDirectory() + "_root_moves" };
	std::string Root{ Base + "/root" };
	bool Created{ true };

	Tree() {
		removeDirectory( Base );
		for ( const char* directory : { "", "/root", "/root/sub", "/other", "/unwatched" } )
			Created = createDirectory( Base + directory ) && Created;
	}

	~Tree() { removeDirectory( Base ); }
};

} // namespace

UTEST( InotifyRootMoves, RenamedRootIsReportedAtItsNewPath ) {
	if ( useGeneric )
		return;
	Tree tree;
	ASSERT_TRUE( tree.Created );
	const std::string renamed( tree.Base + "/renamed" );
	RootListener listener;
	efsw::FileWatcher watcher;
	const efsw::WatchID id = watcher.addWatch( tree.Root, &listener, true );
	ASSERT_GT( id, 0 );
	watcher.watch();
	ASSERT_TRUE( renameFile( tree.Root, renamed ) );
	// Links to it are not its path, wherever they are listed.
	for ( const char* link : { "/a", "/link", "/renamed_link", "/z" } )
		std::filesystem::create_directory_symlink( renamed, tree.Base + link );
	EXPECT_TRUE( listener.reports( renamed, "file" ) );
	EXPECT_TRUE( listener.reports( renamed + "/sub", "below" ) );
	// A new directory is watched too.
	EXPECT_TRUE( createDirectory( renamed + "/new" ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "new" ) );
	EXPECT_TRUE( listener.reports( renamed + "/new", "inside" ) );
	EXPECT_EQ( 0, listener.Missed.load() );

	// Another directory with its old path can be watched.
	ASSERT_TRUE( createDirectory( tree.Root ) );
	const efsw::WatchID second = watcher.addWatch( tree.Root, &listener, true );
	EXPECT_GT( second, 0 );
	EXPECT_TRUE( listener.reports( tree.Root, "other" ) );
	// That path is the second one's first, and then the one that the first was added with.
	watcher.removeWatch( tree.Root );
	ASSERT_EQ( 1u, watcher.directories().size() );
	EXPECT_TRUE( watcher.directories()[0] == renamed + "/" );
	watcher.removeWatch( tree.Root );
	EXPECT_EQ( 0u, watcher.directories().size() );
}

// A directory created just before the rename is looked for when it has moved with the root.
UTEST( InotifyRootMoves, DirectoryCreatedBeforeTheRenameIsWatched ) {
	if ( useGeneric )
		return;
	Tree tree;
	ASSERT_TRUE( tree.Created );
	const std::string renamed( tree.Base + "/renamed" );
	RootListener listener;
	efsw::FileWatcher watcher;
	ASSERT_GT( watcher.addWatch( tree.Root, &listener, true ), 0 );
	// Queued before the events are read.
	ASSERT_TRUE( createDirectory( tree.Root + "/new" ) );
	ASSERT_TRUE( renameFile( tree.Root, renamed + "_first" ) );
	ASSERT_TRUE( renameFile( renamed + "_first", renamed ) );
	watcher.watch();
	EXPECT_TRUE( listener.reports( renamed, "file" ) );
	EXPECT_TRUE( listener.reports( renamed + "/new", "inside" ) );
}

// Where it went cannot be told: the registration ends, and the listener is told.
UTEST( InotifyRootMoves, RootMovedElsewhereEndsItsRegistration ) {
	if ( useGeneric )
		return;
	Tree tree;
	ASSERT_TRUE( tree.Created );
	RootListener listener;
	efsw::FileWatcher watcher;
	const efsw::WatchID id = watcher.addWatch( tree.Root, &listener, true );
	ASSERT_GT( id, 0 );
	watcher.watch();
	ASSERT_TRUE( renameFile( tree.Root, tree.Base + "/unwatched/root" ) );
	EXPECT_TRUE( listener.waitForMissed( 1 ) );
	EXPECT_EQ( 0u, watcher.directories().size() );
	watcher.removeWatch( id );

	EXPECT_TRUE( createFile( tree.Base + "/unwatched/root/file", "x" ) );
	EXPECT_TRUE( createFile( tree.Base + "/unwatched/root/sub/file", "x" ) );
	ASSERT_TRUE( createDirectory( tree.Root ) );
	ASSERT_GT( watcher.addWatch( tree.Root, &listener, true ), 0 );
	EXPECT_TRUE( listener.reports( tree.Root, "again" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Add, "file" ) );
	EXPECT_EQ( 1, listener.Missed.load() );
}

// The listener can watch the path again from the callback, when something else has taken it.
UTEST( InotifyRootMoves, ReplacedRootIsWatchedAgainFromTheCallback ) {
	if ( useGeneric )
		return;
	Tree tree;
	ASSERT_TRUE( tree.Created );
	RootListener listener;
	efsw::FileWatcher watcher;
	listener.Watcher = &watcher;
	listener.Again = tree.Root;
	ASSERT_GT( watcher.addWatch( tree.Root, &listener, true ), 0 );
	ASSERT_TRUE( renameFile( tree.Root, tree.Base + "/unwatched/root" ) );
	ASSERT_TRUE( renameFile( tree.Base + "/other", tree.Root ) );
	watcher.watch();
	EXPECT_TRUE( listener.waitForMissed( 1 ) );
	EXPECT_LT( 0, listener.Added.load() );
	EXPECT_TRUE( listener.reports( tree.Root, "file" ) );
}

// Two registrations end, and the listener of the first one told removes the other.
UTEST( InotifyRootMoves, RegistrationRemovedFromTheCallbackIsNotTold ) {
	if ( useGeneric )
		return;
	Tree tree;
	ASSERT_TRUE( tree.Created );
	RootListener outer, inner, other;
	efsw::FileWatcher watcher;
	const efsw::WatchID outerId = watcher.addWatch( tree.Root, &outer, false );
	ASSERT_GT( outerId, 0 );
	inner.Watcher = &watcher;
	inner.Remove = outerId;
	ASSERT_GT( watcher.addWatch( tree.Root + "/sub", &inner, true ), 0 );
	watcher.watch();
	ASSERT_TRUE( renameFile( tree.Root, tree.Base + "/unwatched/root" ) );
	EXPECT_TRUE( inner.waitForMissed( 1 ) );
	ASSERT_GT( watcher.addWatch( tree.Base + "/other", &other, true ), 0 );
	EXPECT_TRUE( other.reports( tree.Base + "/other", "later" ) );
	EXPECT_EQ( 0, outer.Missed.load() );
	EXPECT_EQ( 1u, watcher.directories().size() );
}

// Another registration sees it arrive.
UTEST( InotifyRootMoves, RootMovedIntoAnotherRegistrationIsReportedAtItsNewPath ) {
	if ( useGeneric )
		return;
	for ( bool recursive : { false, true } ) {
		Tree tree;
		ASSERT_TRUE( tree.Created );
		RootListener root, other;
		efsw::FileWatcher watcher;
		ASSERT_GT( watcher.addWatch( tree.Root, &root, true ), 0 );
		ASSERT_GT( watcher.addWatch( tree.Base + "/other", &other, recursive ), 0 );
		watcher.watch();
		ASSERT_TRUE( renameFile( tree.Root, tree.Base + "/other/moved" ) );
		EXPECT_TRUE( other.waitForActions( efsw::Actions::Add, "moved" ) );
		EXPECT_TRUE( root.reports( tree.Base + "/other/moved", "file" ) );
		EXPECT_TRUE( root.reports( tree.Base + "/other/moved/sub", "below" ) );
		if ( recursive ) {
			EXPECT_TRUE( other.waitForActions( efsw::Actions::Add, "below" ) );
			EXPECT_TRUE( other.reported( tree.Base + "/other/moved/sub/below" ) );
		}
		EXPECT_EQ( 0, root.Missed.load() );
	}
}

// A registration inside the root moves with it, and is not told by its own watch.
UTEST( InotifyRootMoves, RegistrationInsideTheRootMovesWithIt ) {
	if ( useGeneric )
		return;
	Tree tree;
	ASSERT_TRUE( tree.Created );
	RootListener outer, inner;
	efsw::FileWatcher watcher;
	ASSERT_GT( watcher.addWatch( tree.Root, &outer, false ), 0 );
	ASSERT_GT( watcher.addWatch( tree.Root + "/sub", &inner, true ), 0 );
	watcher.watch();
	ASSERT_TRUE( renameFile( tree.Root, tree.Base + "/renamed" ) );
	EXPECT_TRUE( outer.reports( tree.Base + "/renamed", "file" ) );
	EXPECT_TRUE( inner.reports( tree.Base + "/renamed/sub", "below" ) );
	ASSERT_TRUE( renameFile( tree.Base + "/renamed", tree.Base + "/unwatched/root" ) );
	EXPECT_TRUE( outer.waitForMissed( 1 ) );
	EXPECT_TRUE( inner.waitForMissed( 1 ) );
	EXPECT_EQ( 0u, watcher.directories().size() );
}

namespace {

/// The tree, with a link in root to base/unwatched/target, which nothing else watches.
struct LinkedTree : public Tree {
	std::string Target{ Base + "/unwatched/target" };
	std::string Elsewhere{ Base + "/elsewhere" };
	RootListener Listener, Outer;
	efsw::FileWatcher Watcher;
	efsw::WatchID Id{ 0 };

	LinkedTree( const std::vector<efsw::WatcherOption>& options = {} ) {
		for ( const std::string& directory : { Target, Target + "/sub", Elsewhere } )
			Created = createDirectory( directory ) && Created;
		std::filesystem::create_directory_symlink( Target, Root + "/link" );
		Watcher.followSymlinks( true );
		Watcher.allowOutOfScopeLinks( true );
		Id = Watcher.addWatch( Root, &Listener, true, options );
	}

	~LinkedTree() { Watcher.removeWatch( Id ); }
};

} // namespace

// The target of a followed link is renamed.
UTEST( InotifyRootMoves, RenamedLinkTargetIsReportedAtItsNewPath ) {
	if ( useGeneric )
		return;
	LinkedTree tree;
	ASSERT_TRUE( tree.Created );
	ASSERT_GT( tree.Id, 0 );
	tree.Watcher.watch();
	const std::string renamed( tree.Base + "/unwatched/renamed" );
	ASSERT_TRUE( renameFile( tree.Target, renamed ) );
	EXPECT_TRUE( tree.Listener.reports( renamed, "file" ) );
	EXPECT_TRUE( tree.Listener.reports( renamed + "/sub", "below" ) );
	EXPECT_TRUE( createDirectory( renamed + "/new" ) );
	EXPECT_TRUE( tree.Listener.waitForActions( efsw::Actions::Add, "new" ) );
	EXPECT_TRUE( tree.Listener.reports( renamed + "/new", "inside" ) );
	EXPECT_EQ( 0, tree.Listener.Missed.load() );
	// It is still followed through the link: not once that is deleted.
	EXPECT_TRUE( removeFile( tree.Root + "/link" ) );
	EXPECT_TRUE( tree.Listener.waitForActions( efsw::Actions::Delete, "link" ) );
	EXPECT_TRUE( createFile( renamed + "/late", "x" ) );
	EXPECT_TRUE( waitForPending( tree.Listener, tree.Root ) );
	EXPECT_EQ( -1, tree.Listener.indexOf( efsw::Actions::Add, "late" ) );
}

// Where it went cannot be told: it is not watched anymore, but the registration goes on.
UTEST( InotifyRootMoves, LinkTargetMovedElsewhereIsNotWatchedAnymore ) {
	if ( useGeneric )
		return;
	LinkedTree tree;
	ASSERT_TRUE( tree.Created );
	ASSERT_GT( tree.Id, 0 );
	tree.Watcher.watch();
	ASSERT_TRUE( renameFile( tree.Target, tree.Elsewhere + "/moved" ) );
	EXPECT_TRUE( tree.Listener.waitForMissed( 1 ) );
	EXPECT_TRUE( createFile( tree.Elsewhere + "/moved/late", "x" ) );
	EXPECT_TRUE( createFile( tree.Elsewhere + "/moved/sub/late", "x" ) );
	EXPECT_TRUE( tree.Listener.reports( tree.Root + "/sub", "file" ) );
	EXPECT_EQ( -1, tree.Listener.indexOf( efsw::Actions::Add, "late" ) );
	EXPECT_EQ( 1u, tree.Watcher.directories().size() );
	EXPECT_EQ( 1, tree.Listener.Missed.load() );
}

// Another directory has its path by then: the link leads there.
UTEST( InotifyRootMoves, ReplacedLinkTargetIsFollowed ) {
	if ( useGeneric )
		return;
	LinkedTree tree;
	ASSERT_TRUE( tree.Created );
	ASSERT_GT( tree.Id, 0 );
	ASSERT_TRUE( renameFile( tree.Target, tree.Elsewhere + "/moved" ) );
	ASSERT_TRUE( renameFile( tree.Base + "/other", tree.Target ) );
	tree.Watcher.watch();
	EXPECT_TRUE( tree.Listener.waitForMissed( 1 ) );
	EXPECT_TRUE( tree.Listener.reports( tree.Target, "file" ) );
}

// A root that moves elsewhere takes the link target of another registration with it.
UTEST( InotifyRootMoves, LinkTargetInsideAMovedRootIsNotWatchedAnymore ) {
	if ( useGeneric )
		return;
	LinkedTree tree;
	ASSERT_TRUE( tree.Created );
	ASSERT_GT( tree.Id, 0 );
	RootListener& outer = tree.Outer;
	ASSERT_GT( tree.Watcher.addWatch( tree.Base + "/unwatched", &outer, false ), 0 );
	tree.Watcher.watch();
	ASSERT_TRUE( renameFile( tree.Base + "/unwatched", tree.Elsewhere + "/moved" ) );
	EXPECT_TRUE( outer.waitForMissed( 1 ) );
	EXPECT_TRUE( tree.Listener.waitForMissed( 1 ) );
	EXPECT_TRUE( createFile( tree.Elsewhere + "/moved/target/late", "x" ) );
	EXPECT_TRUE( tree.Listener.reports( tree.Root, "file" ) );
	EXPECT_EQ( -1, tree.Listener.indexOf( efsw::Actions::Add, "late" ) );
	EXPECT_EQ( 1u, tree.Watcher.directories().size() );
}

// The listener removes the registration while the directory that the link leads to by then is
// discovered: it may be deleted once removeWatch() returns, so it is not told of the missed
// actions.
UTEST( InotifyRootMoves, RegistrationRemovedWhileItsLinkIsFollowedAgainIsNotTold ) {
	if ( useGeneric )
		return;
	LinkedTree tree( { { efsw::Options::LinuxProduceSyntheticEvents, 1 } } );
	ASSERT_TRUE( tree.Created );
	ASSERT_GT( tree.Id, 0 );
	tree.Listener.Watcher = &tree.Watcher;
	tree.Listener.Remove = tree.Id;
	tree.Listener.RemoveOnAdd = "found";
	ASSERT_TRUE( createFile( tree.Base + "/other/found", "x" ) );
	ASSERT_TRUE( renameFile( tree.Target, tree.Elsewhere + "/moved" ) );
	ASSERT_TRUE( renameFile( tree.Base + "/other", tree.Target ) );
	tree.Watcher.watch();
	EXPECT_TRUE( tree.Listener.waitForActions( efsw::Actions::Add, "found" ) );
	// Reported by the same thread, after it is done with the move.
	ASSERT_GT( tree.Watcher.addWatch( tree.Elsewhere, &tree.Outer, false ), 0 );
	EXPECT_TRUE( tree.Outer.reports( tree.Elsewhere, "later" ) );
	EXPECT_EQ( 0, tree.Listener.Missed.load() );
}

// A directory that took the path of the renamed target is registered before the rename is handled:
// that registration, and what it watches below, are not of the directory renamed.
UTEST( InotifyRootMoves, ReplacementOfARenamedLinkTargetKeepsItsPath ) {
	if ( useGeneric )
		return;
	LinkedTree tree;
	ASSERT_TRUE( tree.Created );
	ASSERT_GT( tree.Id, 0 );
	const std::string renamed( tree.Base + "/unwatched/renamed" );
	ASSERT_TRUE( renameFile( tree.Target, renamed ) );
	ASSERT_TRUE( createDirectory( tree.Target ) );
	ASSERT_TRUE( createDirectory( tree.Target + "/sub" ) );
	ASSERT_GT( tree.Watcher.addWatch( tree.Target, &tree.Outer, true ), 0 );
	tree.Watcher.watch();
	EXPECT_TRUE( tree.Listener.reports( renamed, "old" ) );
	EXPECT_TRUE( tree.Listener.reports( renamed + "/sub", "old_below" ) );
	EXPECT_TRUE( tree.Outer.reports( tree.Target, "new" ) );
	EXPECT_TRUE( tree.Outer.reports( tree.Target + "/sub", "new_below" ) );
}

// The same for a directory inside the replacement of a root.
UTEST( InotifyRootMoves, RegistrationInsideTheReplacementOfARenamedRootKeepsItsPath ) {
	if ( useGeneric )
		return;
	Tree tree;
	ASSERT_TRUE( tree.Created );
	const std::string renamed( tree.Base + "/renamed" );
	RootListener root, inner;
	efsw::FileWatcher watcher;
	ASSERT_GT( watcher.addWatch( tree.Root, &root, false ), 0 );
	ASSERT_TRUE( renameFile( tree.Root, renamed ) );
	for ( const char* directory : { "", "/sub", "/sub/deep" } )
		ASSERT_TRUE( createDirectory( tree.Root + directory ) );
	ASSERT_GT( watcher.addWatch( tree.Root + "/sub", &inner, true ), 0 );
	watcher.watch();
	EXPECT_TRUE( root.reports( renamed, "old" ) );
	EXPECT_TRUE( inner.reports( tree.Root + "/sub", "new" ) );
	EXPECT_TRUE( inner.reports( tree.Root + "/sub/deep", "new_below" ) );
}

// And when a watch of the parent directory tells the new path.
UTEST( InotifyRootMoves, ReplacementOfADirectoryRenamedInAWatchedOneKeepsItsPath ) {
	if ( useGeneric )
		return;
	Tree tree;
	ASSERT_TRUE( tree.Created );
	const std::string renamed( tree.Base + "/renamed" );
	RootListener parent, root, inner;
	efsw::FileWatcher watcher;
	ASSERT_GT( watcher.addWatch( tree.Base, &parent, false ), 0 );
	ASSERT_GT( watcher.addWatch( tree.Root, &root, false ), 0 );
	ASSERT_TRUE( renameFile( tree.Root, renamed ) );
	for ( const char* directory : { "", "/sub", "/sub/deep" } )
		ASSERT_TRUE( createDirectory( tree.Root + directory ) );
	ASSERT_GT( watcher.addWatch( tree.Root + "/sub", &inner, true ), 0 );
	watcher.watch();
	EXPECT_TRUE( parent.waitForActions( efsw::Actions::Moved, "renamed" ) );
	EXPECT_TRUE( root.reports( renamed, "old" ) );
	EXPECT_TRUE( inner.reports( tree.Root + "/sub", "new" ) );
	EXPECT_TRUE( inner.reports( tree.Root + "/sub/deep", "new_below" ) );
}

namespace {

/// base is watched, not recursively, and root/sub is a recursive registration, made before or after
/// the first renames. All of it is queued before the events are read.
struct QueuedRenames : public Tree {
	RootListener Parent, Inner;
	efsw::FileWatcher Watcher;

	QueuedRenames() { Created = Watcher.addWatch( Base, &Parent, false ) > 0 && Created; }

	bool watchInner() { return Watcher.addWatch( Root + "/sub", &Inner, true ) > 0; }

	bool rename( const char* from, const char* to ) { return renameFile( Base + from, Base + to ); }

	bool replaceRoot() { return createDirectory( Root ) && createDirectory( Root + "/sub" ); }
};

} // namespace

// What happens between two renames is reported at the path it had then, also when the second one
// takes the directory back to where it was.
UTEST( InotifyRootMoves, FileCreatedBeforeTheDirectoryReturnsIsReportedWhereItWas ) {
	if ( useGeneric )
		return;
	QueuedRenames tree;
	ASSERT_TRUE( tree.Created );
	ASSERT_TRUE( tree.watchInner() );
	ASSERT_TRUE( tree.rename( "/root", "/away" ) );
	ASSERT_TRUE( createFile( tree.Base + "/away/sub/between", "x" ) );
	ASSERT_TRUE( tree.rename( "/away", "/root" ) );
	tree.Watcher.watch();
	EXPECT_TRUE( tree.Inner.waitForActions( efsw::Actions::Add, "between" ) );
	EXPECT_TRUE( tree.Inner.reported( tree.Base + "/away/sub/between" ) );
	EXPECT_TRUE( tree.Inner.reports( tree.Root + "/sub", "after" ) );
}

// The directory renamed is renamed again: its first new path is not there when it is handled.
UTEST( InotifyRootMoves, ReplacementOfADirectoryRenamedTwiceKeepsItsPath ) {
	if ( useGeneric )
		return;
	QueuedRenames tree;
	ASSERT_TRUE( tree.Created );
	ASSERT_TRUE( tree.rename( "/root", "/away" ) );
	ASSERT_TRUE( tree.rename( "/away", "/further" ) );
	ASSERT_TRUE( tree.replaceRoot() );
	ASSERT_TRUE( tree.watchInner() );
	tree.Watcher.watch();
	EXPECT_TRUE( tree.Inner.reports( tree.Root + "/sub", "file" ) );
}

// The replacement is renamed too: it is not at the path that it was registered with either.
UTEST( InotifyRootMoves, ReplacementRenamedAfterItsRegistrationIsReportedAtItsNewPath ) {
	if ( useGeneric )
		return;
	QueuedRenames tree;
	ASSERT_TRUE( tree.Created );
	ASSERT_TRUE( tree.rename( "/root", "/away" ) );
	ASSERT_TRUE( tree.replaceRoot() );
	ASSERT_TRUE( tree.watchInner() );
	ASSERT_TRUE( createFile( tree.Root + "/sub/first", "x" ) );
	ASSERT_TRUE( tree.rename( "/root", "/second" ) );
	tree.Watcher.watch();
	EXPECT_TRUE( tree.Inner.waitForActions( efsw::Actions::Add, "first" ) );
	EXPECT_TRUE( tree.Inner.reported( tree.Root + "/sub/first" ) );
	EXPECT_TRUE( tree.Inner.reports( tree.Base + "/second/sub", "file" ) );
}

// The same while events are handled: those read before count too. The callback holds the event
// thread, so that the rename is queued when the replacement is registered.
UTEST( InotifyRootMoves, ReplacementRegisteredFromACallbackKeepsItsPath ) {
	if ( useGeneric )
		return;
	struct ReplacingListener : public RootListener {
		QueuedRenames* Tree{ NULL };
		std::atomic<bool> Replaced{ false };

		void handleFileAction( efsw::WatchID id, const std::string& directory,
							   const std::string& filename, efsw::Action action,
							   const std::string& oldFilename ) override {
			if ( action == efsw::Actions::Add && filename == "last" )
				Replaced =
					Tree->rename( "/root", "/away" ) && Tree->replaceRoot() && Tree->watchInner();
			RootListener::handleFileAction( id, directory, filename, action, oldFilename );
		}
	} replacing;
	QueuedRenames tree;
	ASSERT_TRUE( tree.Created );
	replacing.Tree = &tree;
	ASSERT_GT( tree.Watcher.addWatch( tree.Base + "/other", &replacing, false ), 0 );
	// Longer than what is queued later.
	for ( int i = 0; i < 100; i++ )
		ASSERT_TRUE( createFile( tree.Base + "/other/" + std::to_string( i ), "x" ) );
	tree.Watcher.watch();
	ASSERT_TRUE( createFile( tree.Base + "/other/last", "x" ) );
	EXPECT_TRUE( tree.Parent.waitForActions( efsw::Actions::Moved, "away" ) );
	EXPECT_TRUE( replacing.Replaced.load() );
	EXPECT_TRUE( tree.Inner.reports( tree.Root + "/sub", "file" ) );
}

#endif
