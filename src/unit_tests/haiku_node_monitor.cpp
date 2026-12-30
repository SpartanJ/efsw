#include "test_util.hpp"
#include "utest.h"
#include <efsw/FileInfo.hpp>
#include <efsw/FileSystem.hpp>
#include <efsw/FileWatcherHaiku.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_HAIKU

#include <Looper.h>
#include <NodeMonitor.h>
#include <atomic>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <memory>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace efsw_test;

namespace {

// Keeps the directory each file was reported as added in.
struct AddListener : public TestListener {
	std::mutex DirectoriesLock;
	std::map<std::string, std::string> Directories;

	void handleFileAction( efsw::WatchID id, const std::string& directory,
						   const std::string& filename, efsw::Action action,
						   const std::string& oldFilename = "" ) override {
		if ( action == efsw::Actions::Add ) {
			std::lock_guard<std::mutex> lock( DirectoriesLock );
			Directories[filename] = directory;
		}
		TestListener::handleFileAction( id, directory, filename, action, oldFilename );
	}

	std::atomic<int> Missed{ 0 };

	void handleMissedFileActions( efsw::WatchID, const std::string& ) override { ++Missed; }

	std::string directoryOfAdd( const std::string& filename ) {
		std::lock_guard<std::mutex> lock( DirectoriesLock );
		return Directories[filename];
	}
};

// Changes made before watch() wait in the queue, so the backend lists directories that are
// ahead of the messages it is handling: deterministically, what is otherwise a race.
struct QueuedChanges {
	std::string Root{ getTemporaryDirectory() + "_queued" };
	efsw::FileWatcher Watcher{ false, 50 };
	AddListener Listener;
	efsw::WatchID Id{ 0 };

	/// @param directories The ones in the root when it is registered, parents first.
	QueuedChanges( std::initializer_list<const char*> directories = {} ) {
		removeDirectory( Root );
		createDirectory( Root );
		for ( const char* directory : directories )
			createDirectory( Root + directory );
		Id = Watcher.addWatch( Root, &Listener, true );
	}

	~QueuedChanges() {
		Watcher.removeWatch( Id );
		removeDirectory( Root );
	}

	/// Whether a file created there is reported once, with that directory.
	bool reportsIn( const std::string& directory, const std::string& name ) {
		if ( !createFile( Root + directory + "/" + name, "x" ) ||
			 !Listener.waitForActions( efsw::Actions::Add, name ) ||
			 !waitForPending( Listener, Root ) )
			return false;
		int reported = 0;
		for ( const auto& event : Listener.getEvents() )
			if ( std::get<0>( event ) == efsw::Actions::Add && std::get<1>( event ) == name )
				++reported;
		return reported == 1 && Listener.directoryOfAdd( name ) == Root + directory + "/";
	}
};

} // namespace

// The directory was renamed, with another inside, before its creation is handled.
UTEST( HaikuNodeMonitor, DirectoryRenamedBeforeItsCreationIsHandled ) {
	if ( useGeneric )
		return;
	QueuedChanges changes;
	ASSERT_GT( changes.Id, 0 );
	ASSERT_TRUE( createDirectory( changes.Root + "/first" ) );
	ASSERT_TRUE( createDirectory( changes.Root + "/first/inner" ) );
	ASSERT_TRUE( renameFile( changes.Root + "/first", changes.Root + "/second" ) );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	EXPECT_TRUE( changes.Listener.checkEvent( efsw::Actions::Add, "first" ) );
	EXPECT_TRUE( changes.Listener.checkEvent( efsw::Actions::Moved, "second", "first" ) );
	EXPECT_TRUE( changes.reportsIn( "/second/inner", "file" ) );
}

// A directory and the one it holds swap places: the listings show the end, the messages the way.
UTEST( HaikuNodeMonitor, DirectoriesThatSwapPlacesBeforeTheyAreHandled ) {
	if ( useGeneric )
		return;
	QueuedChanges changes;
	ASSERT_GT( changes.Id, 0 );
	ASSERT_TRUE( createDirectory( changes.Root + "/outer" ) );
	ASSERT_TRUE( createDirectory( changes.Root + "/outer/inner" ) );
	ASSERT_TRUE( renameFile( changes.Root + "/outer/inner", changes.Root + "/inner" ) );
	ASSERT_TRUE( renameFile( changes.Root + "/outer", changes.Root + "/inner/outer" ) );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	EXPECT_TRUE( changes.reportsIn( "/inner", "one" ) );
	EXPECT_TRUE( changes.reportsIn( "/inner/outer", "two" ) );
}

// The new directory is listed holding one that has not been moved into it yet, by the messages:
// what happened in that one before is reported where it was.
UTEST( HaikuNodeMonitor, ChangeInADirectoryListedWhereItIsMovedLater ) {
	if ( useGeneric )
		return;
	QueuedChanges changes{ "/moving" };
	ASSERT_GT( changes.Id, 0 );
	ASSERT_TRUE( createDirectory( changes.Root + "/created" ) );
	ASSERT_TRUE( createFile( changes.Root + "/moving/before", "x" ) );
	ASSERT_TRUE( renameFile( changes.Root + "/moving", changes.Root + "/created/moving" ) );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	const std::string expected( changes.Root + "/moving/" );
	const std::string reported( changes.Listener.directoryOfAdd( "before" ) );
	EXPECT_STREQ( expected.c_str(), reported.c_str() );
	EXPECT_TRUE( changes.reportsIn( "/created/moving", "after" ) );
}

// A directory went into another and came back, and then the other went below it. The other is
// already listed there when the first of these moves is handled: a loop, if it were believed.
UTEST( HaikuNodeMonitor, DirectoryMovedIntoOneListedBelowIt ) {
	if ( useGeneric )
		return;
	const std::string outside = getTemporaryDirectory() + "_queued_outside";
	removeDirectory( outside );
	ASSERT_TRUE( createDirectory( outside ) );
	QueuedChanges changes{ "/first" };
	ASSERT_GT( changes.Id, 0 );
	ASSERT_TRUE( createDirectory( changes.Root + "/first/sub" ) );
	ASSERT_TRUE( renameFile( changes.Root + "/first", outside + "/first" ) );
	ASSERT_TRUE( renameFile( outside + "/first", changes.Root + "/first" ) );
	ASSERT_TRUE( renameFile( outside, changes.Root + "/first/sub/second" ) );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	EXPECT_TRUE( changes.reportsIn( "/first", "one" ) );
	EXPECT_TRUE( changes.reportsIn( "/first/sub/second", "two" ) );
}

namespace {

// Watches a directory too, to know when the system has sent the messages of a change: it does so
// from another thread, a moment after the change.
struct SentMessages {
	BLooper* Target;
	port_id Port;

	SentMessages( const std::string& directory ) {
		// The port has the name of its looper, and is found by it: unique in the system.
		const std::string name( "efsw sent " + std::to_string( getpid() ) );
		Target = new BLooper( name.c_str() );
		Port = find_port( name.c_str() );
		Target->Unlock();
		struct stat info;
		stat( directory.c_str(), &info );
		node_ref node;
		node.device = info.st_dev;
		node.node = info.st_ino;
		watch_node( &node, B_WATCH_DIRECTORY, Target );
	}

	~SentMessages() {
		stop_watching( Target );
		Target->Lock();
		Target->Quit();
	}

	/// Waits for that many messages. They are sent to every target before those of the next change.
	bool wait( int count ) {
		for ( ; count > 0; count-- ) {
			char buffer[4096];
			int32 code;
			if ( read_port_etc( Port, &code, buffer, sizeof( buffer ), B_TIMEOUT, 2000000 ) < 0 )
				return false;
		}
		return true;
	}
};

} // namespace

namespace {

// Holds the thread that reads the messages at the next one, so that the others stay in the port.
struct HeldReader : public efsw::FileWatcherHaiku {
	std::mutex HoldLock;
	std::condition_variable Released;
	bool Held{ false };

	HeldReader( efsw::FileWatcher* owner ) : FileWatcherHaiku( owner, 50 ) {}

	void hold( bool held ) {
		std::lock_guard<std::mutex> lock( HoldLock );
		Held = held;
		Released.notify_all();
	}

	void messageRead() override {
		std::unique_lock<std::mutex> lock( HoldLock );
		Released.wait( lock, [this] { return !Held; } );
	}
};

} // namespace

// A registration does not receive the changes queued for another one that watched its directory
// before, even when they are still in the port. One that the system sends after the registration
// was made, a moment after the change, is reported.
UTEST( HaikuNodeMonitor, NewRegistrationIgnoresOlderChanges ) {
	if ( useGeneric )
		return;
	const std::string root = getTemporaryDirectory() + "_held";
	removeDirectory( root );
	ASSERT_TRUE( createDirectory( root ) );
	{
		TestListener older, newer;
		efsw::FileWatcher owner( true );
		HeldReader watcher( &owner );
		ASSERT_TRUE( watcher.initOK() );
		const efsw::WatchID first = watcher.addWatch( root, &older, true, {} );
		ASSERT_GT( first, 0 );
		watcher.hold( true );
		bool created = true;
		{
			SentMessages sent( root );
			for ( const char* name : { "/first", "/older", "/last" } )
				created = createFile( root + name, "x" ) && created;
			// With the message of the last one, those of the others were sent to the backend too.
			created = sent.wait( 3 ) && created;
		}
		watcher.removeWatch( first );
		const efsw::WatchID second = watcher.addWatch( root, &newer, true, {} );
		watcher.hold( false );
		EXPECT_TRUE( created );
		EXPECT_GT( second, 0 );
		watcher.watch();
		EXPECT_TRUE( waitForPending( newer, root ) );
		EXPECT_EQ( -1, newer.indexOf( efsw::Actions::Add, "older" ) );
		EXPECT_EQ( 0u, older.getEventCount() );
	}
	removeDirectory( root );
}

// Each monitored directory of a move gets a copy of its message, and so does the entry.
UTEST( HaikuNodeMonitor, MoveBetweenMonitoredDirectoriesIsReportedOnce ) {
	if ( useGeneric )
		return;
	QueuedChanges changes;
	ASSERT_GT( changes.Id, 0 );
	ASSERT_TRUE( createDirectory( changes.Root + "/from" ) );
	ASSERT_TRUE( createDirectory( changes.Root + "/to" ) );
	ASSERT_TRUE( createDirectory( changes.Root + "/from/moving" ) );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	changes.Listener.clearEvents();
	ASSERT_TRUE( renameFile( changes.Root + "/from/moving", changes.Root + "/to/moving" ) );
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	int added = 0, deleted = 0;
	for ( const auto& event : changes.Listener.getEvents() ) {
		if ( std::get<1>( event ) != "moving" )
			continue;
		added += std::get<0>( event ) == efsw::Actions::Add;
		deleted += std::get<0>( event ) == efsw::Actions::Delete;
	}
	EXPECT_EQ( 1, added );
	EXPECT_EQ( 1, deleted );
}

// The stat changes that are not of the contents are not reported.
UTEST( HaikuNodeMonitor, PermissionsAreNotAModification ) {
	if ( useGeneric )
		return;
	QueuedChanges changes;
	ASSERT_GT( changes.Id, 0 );
	ASSERT_TRUE( createFile( changes.Root + "/file", "x" ) );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForAllPending( changes.Listener, changes.Root ) );
	changes.Listener.clearEvents();
	ASSERT_EQ( 0, chmod( ( changes.Root + "/file" ).c_str(), 0600 ) );
	EXPECT_TRUE( waitForAllPending( changes.Listener, changes.Root ) );
	EXPECT_EQ( -1, changes.Listener.indexOf( efsw::Actions::Modified, "file" ) );
}

// The limit of node monitors is raised when a tree needs more.
UTEST( HaikuNodeMonitor, RaisesTheLimitOfMonitors ) {
	if ( useGeneric )
		return;
	struct rlimit original;
	ASSERT_EQ( 0, getrlimit( RLIMIT_NOVMON, &original ) );
	QueuedChanges changes;
	ASSERT_GT( changes.Id, 0 );
	for ( int i = 0; i < 20; i++ )
		ASSERT_TRUE( createDirectory( changes.Root + "/dir" + std::to_string( i ) ) );
	struct rlimit lowered( original );
	lowered.rlim_cur = 10;
	ASSERT_EQ( 0, setrlimit( RLIMIT_NOVMON, &lowered ) );
	changes.Watcher.watch();
	const bool reported =
		waitForPending( changes.Listener, changes.Root ) && changes.reportsIn( "/dir19", "file" );
	setrlimit( RLIMIT_NOVMON, &original );
	EXPECT_TRUE( reported );
}

namespace {

// Uses up every node monitor the process may have, with nodes that do not exist: the hard limit
// cannot be lowered.
struct NoMonitorsLeft {
	struct rlimit Original;
	BLooper* Other;
	status_t Status{ B_OK };

	NoMonitorsLeft() : Other( new BLooper( "other monitors" ) ) {
		Other->Run();
		getrlimit( RLIMIT_NOVMON, &Original );
		struct rlimit raised( Original );
		raised.rlim_cur = raised.rlim_max;
		setrlimit( RLIMIT_NOVMON, &raised );
		struct stat info;
		stat( "/boot", &info );
		for ( rlim_t used = 0; Status == B_OK && used <= raised.rlim_max; used++ ) {
			node_ref node;
			node.device = info.st_dev;
			node.node = ( static_cast<ino_t>( 1 ) << 40 ) + used;
			Status = watch_node( &node, B_WATCH_DIRECTORY, Other );
		}
	}

	~NoMonitorsLeft() { release(); }

	void release() {
		if ( NULL == Other )
			return;
		stop_watching( Other );
		Other->Lock();
		Other->Quit();
		Other = NULL;
		setrlimit( RLIMIT_NOVMON, &Original );
	}
};

} // namespace

// Without monitors left, a new registration is polled as a whole.
UTEST( HaikuNodeMonitor, RegistrationWithoutMonitorsIsPolled ) {
	if ( useGeneric )
		return;
	NoMonitorsLeft exhausted;
	ASSERT_EQ( B_NO_MEMORY, exhausted.Status );
	const std::string tree = getTemporaryDirectory() + "_polled";
	removeDirectory( tree );
	ASSERT_TRUE( createDirectory( tree ) );
	ASSERT_TRUE( createDirectory( tree + "/sub" ) );
	{
		AddListener listener;
		efsw::FileWatcher watcher( false, 50 );
		// The event thread already waits when there is something to poll.
		watcher.watch();
		const efsw::WatchID id = watcher.addWatch( tree, &listener, true );
		ASSERT_GT( id, 0 );
		EXPECT_EQ( efsw::Errors::FileRepeated, watcher.addWatch( tree, &listener, true ) );
		EXPECT_TRUE( createFile( tree + "/sub/file", "x" ) );
		EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "file" ) );
		EXPECT_TRUE( writeFile( tree + "/sub/file", "longer" ) );
		EXPECT_TRUE( listener.waitForActions( efsw::Actions::Modified, "file" ) );
		std::remove( ( tree + "/sub/file" ).c_str() );
		EXPECT_TRUE( listener.waitForActions( efsw::Actions::Delete, "file" ) );
		watcher.removeWatch( id );
		EXPECT_EQ( 0u, watcher.directories().size() );
	}
	removeDirectory( tree );
}

// In a registration made before, only the new directories are polled. They move with the
// directories that hold them, and new ones are monitored once there are monitors again.
UTEST( HaikuNodeMonitor, NewDirectoriesWithoutMonitorsArePolled ) {
	if ( useGeneric )
		return;
	QueuedChanges changes{ "/native" };
	ASSERT_GT( changes.Id, 0 );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	{
		NoMonitorsLeft exhausted;
		ASSERT_EQ( B_NO_MEMORY, exhausted.Status );
		EXPECT_TRUE( createDirectory( changes.Root + "/native/polled" ) );
		EXPECT_TRUE( changes.Listener.waitForActions( efsw::Actions::Add, "polled" ) );
		EXPECT_TRUE( changes.reportsIn( "/native/polled", "one" ) );
		EXPECT_TRUE( createDirectory( changes.Root + "/native/polled/deep" ) );
		EXPECT_TRUE( changes.Listener.waitForActions( efsw::Actions::Add, "deep" ) );
		EXPECT_TRUE( changes.reportsIn( "/native/polled/deep", "two" ) );

		changes.Listener.clearEvents();
		EXPECT_TRUE( renameFile( changes.Root + "/native", changes.Root + "/renamed" ) );
		EXPECT_TRUE( changes.Listener.waitForActions( efsw::Actions::Moved, "renamed" ) );
		EXPECT_TRUE( changes.reportsIn( "/renamed/polled/deep", "three" ) );
		EXPECT_TRUE( renameFile( changes.Root + "/renamed/polled", changes.Root + "/other" ) );
		EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
		EXPECT_TRUE( changes.reportsIn( "/other/deep", "four" ) );
		// What it holds moved with it: neither deleted nor added again.
		for ( const char* name : { "one", "two" } ) {
			EXPECT_EQ( -1, changes.Listener.indexOf( efsw::Actions::Delete, name ) );
			EXPECT_EQ( -1, changes.Listener.indexOf( efsw::Actions::Add, name ) );
		}
		EXPECT_TRUE( changes.reportsIn( "/renamed", "native" ) );
	}
	EXPECT_TRUE( createDirectory( changes.Root + "/later" ) );
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	EXPECT_TRUE( changes.reportsIn( "/later", "file" ) );
}

// A polled directory moves to another registration with a change not reported yet: a Moved would
// hide it.
UTEST( HaikuNodeMonitor, PolledDirectoryMovedToAnotherRegistrationIsDeletedAndAdded ) {
	if ( useGeneric )
		return;
	const std::string root = getTemporaryDirectory() + "_between";
	removeDirectory( root );
	for ( const char* directory : { "", "/from", "/to" } )
		ASSERT_TRUE( createDirectory( root + directory ) );
	{
		// So long that no scan comes between the change and the move.
		efsw::FileWatcher watcher( false, 60000 );
		AddListener from, to;
		const std::vector<efsw::WatcherOption> options = {
			{ efsw::Options::ReportCrossDirectoryMoves, 1 } };
		ASSERT_GT( watcher.addWatch( root + "/from", &from, true, options ), 0 );
		ASSERT_GT( watcher.addWatch( root + "/to", &to, true, options ), 0 );
		watcher.watch();
		{
			NoMonitorsLeft exhausted;
			ASSERT_EQ( B_NO_MEMORY, exhausted.Status );
			ASSERT_TRUE( createDirectory( root + "/from/holder" ) );
			EXPECT_TRUE( waitForPending( from, root + "/from" ) );
		}
		EXPECT_TRUE( createFile( root + "/from/holder/unreported", "x" ) );
		EXPECT_TRUE( renameFile( root + "/from/holder", root + "/to/holder" ) );
		EXPECT_TRUE( waitForPending( from, root + "/from" ) );
		EXPECT_TRUE( waitForPending( to, root + "/to" ) );
		EXPECT_NE( -1, from.indexOf( efsw::Actions::Delete, "holder" ) );
		EXPECT_NE( -1, to.indexOf( efsw::Actions::Add, "holder" ) );
		EXPECT_EQ( -1, to.indexOf( efsw::Actions::Moved, "holder" ) );
	}
	removeDirectory( root );
}

namespace {

// As when another directory takes the path of the polled one just before its generic watch is
// created: when it is found, and again in the scan after that.
struct LateFallback : public efsw::FileWatcherHaiku {
	std::mutex AttemptsLock;
	std::condition_variable Attempted;
	int Attempts{ 0 };

	LateFallback( efsw::FileWatcher* owner ) : FileWatcherHaiku( owner, 50 ) {}

	void createFallback( Directory* directory ) override {
		std::lock_guard<std::mutex> lock( AttemptsLock );
		if ( ++Attempts > 2 )
			FileWatcherHaiku::createFallback( directory );
		Attempted.notify_one();
	}

	bool waitForAttempts( int count ) {
		std::unique_lock<std::mutex> lock( AttemptsLock );
		return Attempted.wait_for( lock, std::chrono::seconds( 5 ),
								   [&] { return Attempts >= count; } );
	}
};

} // namespace

// A scan skips a directory that has no generic watch yet, and a later one creates it.
UTEST( HaikuNodeMonitor, PolledDirectoryWithoutItsWatchIsSkipped ) {
	if ( useGeneric )
		return;
	const std::string root = getTemporaryDirectory() + "_late";
	removeDirectory( root );
	ASSERT_TRUE( createDirectory( root ) );
	{
		AddListener listener;
		efsw::FileWatcher owner( true );
		LateFallback watcher( &owner );
		ASSERT_GT( watcher.addWatch( root, &listener, true, {} ), 0 );
		watcher.watch();
		NoMonitorsLeft exhausted;
		ASSERT_EQ( B_NO_MEMORY, exhausted.Status );
		EXPECT_TRUE( createDirectory( root + "/polled" ) );
		EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "polled" ) );
		EXPECT_TRUE( watcher.waitForAttempts( 3 ) );
		EXPECT_TRUE( createFile( root + "/polled/file", "x" ) );
		EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "file" ) );
	}
	removeDirectory( root );
}

// A listener removes its registration from a callback of the polling.
UTEST( HaikuNodeMonitor, PolledRegistrationRemovedFromItsCallback ) {
	if ( useGeneric )
		return;
	struct RemovingListener : public TestListener {
		efsw::FileWatcher* Watcher{ NULL };

		void handleFileAction( efsw::WatchID id, const std::string& directory,
							   const std::string& filename, efsw::Action action,
							   const std::string& oldFilename = "" ) override {
			Watcher->removeWatch( id );
			TestListener::handleFileAction( id, directory, filename, action, oldFilename );
		}
	};
	NoMonitorsLeft exhausted;
	ASSERT_EQ( B_NO_MEMORY, exhausted.Status );
	const std::string tree = getTemporaryDirectory() + "_polled";
	removeDirectory( tree );
	ASSERT_TRUE( createDirectory( tree ) );
	{
		RemovingListener listener;
		efsw::FileWatcher watcher( false, 50 );
		listener.Watcher = &watcher;
		ASSERT_GT( watcher.addWatch( tree, &listener, true ), 0 );
		EXPECT_TRUE( createFile( tree + "/one", "x" ) );
		EXPECT_TRUE( createFile( tree + "/two", "x" ) );
		watcher.watch();
		EXPECT_TRUE( listener.waitForAnyAction( { efsw::Actions::Add }, "one" ) ||
					 listener.waitForAnyAction( { efsw::Actions::Add }, "two" ) );
		EXPECT_EQ( 0u, watcher.directories().size() );
		EXPECT_EQ( 1u, listener.getEventCount() );
	}
	removeDirectory( tree );
}

namespace {

// "base/x/watched" is registered, and holds a relative link to a directory outside of it. What
// "../../target" is depends on where the link is: "base/x/target" from "watched/a", and
// "base/target" from "watched".
struct RelativeLink {
	std::string Base{ getTemporaryDirectory() + "_relative" };
	std::string Watched{ Base + "/x/watched" };
	AddListener Listener;
	efsw::FileWatcher Watcher{ false, 50 };
	efsw::WatchID Id{ 0 };

	RelativeLink( std::initializer_list<const char*> directories, const char* link,
				  const char* target ) {
		removeDirectory( Base );
		for ( const char* directory : { "", "/target", "/x", "/x/target", "/x/watched" } )
			createDirectory( Base + directory );
		for ( const char* directory : directories )
			createDirectory( Watched + directory );
		std::filesystem::create_directory_symlink( target, Watched + link );
		Watcher.followSymlinks( true );
		Watcher.allowOutOfScopeLinks( true );
		Id = Watcher.addWatch( Watched, &Listener, true );
		Watcher.watch();
	}

	~RelativeLink() {
		Watcher.removeWatch( Id );
		removeDirectory( Base );
	}

	bool reports( const std::string& directory, const std::string& name ) {
		return createFile( Base + directory + "/" + name, "x" ) &&
			   Listener.waitForActions( efsw::Actions::Add, name ) &&
			   efsw::FileInfo( Listener.directoryOfAdd( name ) ).identity() ==
				   efsw::FileInfo( Base + directory ).identity();
	}

	bool ignores( const std::string& directory, const std::string& name ) {
		return createFile( Base + directory + "/" + name, "x" ) &&
			   waitForPending( Listener, Watched ) && waitForPending( Listener, Watched ) &&
			   Listener.indexOf( efsw::Actions::Add, name ) == -1;
	}
};

// Leaves the process without file descriptors.
struct NoDescriptorsLeft {
	std::vector<int> Taken;

	NoDescriptorsLeft() {
		for ( int fd = open( "/", O_RDONLY ); fd >= 0; fd = dup( Taken[0] ) )
			Taken.push_back( fd );
	}

	~NoDescriptorsLeft() { release(); }

	void release() {
		for ( int fd : Taken )
			close( fd );
		Taken.clear();
	}
};

} // namespace

// A relative link that is moved can lead to another directory: that one is followed from then on.
UTEST( HaikuNodeMonitor, RelativeLinkIsFollowedToWhereItLeadsOnceMoved ) {
	if ( useGeneric )
		return;
	RelativeLink link( { "/a" }, "/a/link", "../../target" );
	ASSERT_GT( link.Id, 0 );
	ASSERT_TRUE( link.reports( "/x/target", "before" ) );
	ASSERT_TRUE( renameFile( link.Watched + "/a/link", link.Watched + "/link" ) );
	EXPECT_TRUE( waitForPending( link.Listener, link.Watched ) );
	EXPECT_TRUE( link.reports( "/target", "after" ) );
	EXPECT_TRUE( link.ignores( "/x/target", "old" ) );
}

// So can one in a directory that is moved.
UTEST( HaikuNodeMonitor, RelativeLinkIsFollowedToWhereItLeadsOnceItsDirectoryMoved ) {
	if ( useGeneric )
		return;
	RelativeLink link( { "/a", "/a/holder", "/a/holder/sub" }, "/a/holder/sub/link",
					   "../../../../target" );
	ASSERT_GT( link.Id, 0 );
	ASSERT_TRUE( link.reports( "/x/target", "before" ) );
	ASSERT_TRUE( renameFile( link.Watched + "/a/holder", link.Watched + "/holder" ) );
	EXPECT_TRUE( waitForPending( link.Listener, link.Watched ) );
	EXPECT_TRUE( link.reports( "/target", "after" ) );
	EXPECT_TRUE( link.ignores( "/x/target", "old" ) );
}

// And one in a root that is moved, where nothing else is watched.
UTEST( HaikuNodeMonitor, RelativeLinkIsFollowedToWhereItLeadsOnceTheRootMoved ) {
	if ( useGeneric )
		return;
	RelativeLink link( {}, "/link", "../target" );
	ASSERT_GT( link.Id, 0 );
	ASSERT_TRUE( link.reports( "/x/target", "before" ) );
	ASSERT_TRUE( renameFile( link.Watched, link.Base + "/watched" ) );
	link.Watched = link.Base + "/watched";
	EXPECT_TRUE( waitForPending( link.Listener, link.Watched ) );
	EXPECT_TRUE( link.reports( "/target", "after" ) );
	EXPECT_TRUE( link.ignores( "/x/target", "old" ) );
}

// One that led nowhere can lead somewhere once moved, and the other way around.
UTEST( HaikuNodeMonitor, RelativeLinkIsFollowedOnlyWhileItLeadsSomewhere ) {
	if ( useGeneric )
		return;
	RelativeLink link( { "/a", "/a/b" }, "/a/b/link", "../../target" );
	ASSERT_GT( link.Id, 0 );
	ASSERT_TRUE( renameFile( link.Watched + "/a/b/link", link.Watched + "/a/link" ) );
	EXPECT_TRUE( waitForPending( link.Listener, link.Watched ) );
	EXPECT_TRUE( link.reports( "/x/target", "somewhere" ) );
	ASSERT_TRUE( renameFile( link.Watched + "/a/link", link.Watched + "/a/b/link" ) );
	EXPECT_TRUE( waitForPending( link.Listener, link.Watched ) );
	EXPECT_TRUE( link.ignores( "/x/target", "nowhere" ) );
}

// A new directory that cannot be read, here without file descriptors, is not covered: said.
UTEST( HaikuNodeMonitor, ReportsThatADirectoryCannotBeDiscovered ) {
	if ( useGeneric )
		return;
	const std::string arriving = getTemporaryDirectory() + "_arriving";
	removeDirectory( arriving );
	ASSERT_TRUE( createDirectory( arriving ) );
	ASSERT_TRUE( createDirectory( arriving + "/sub" ) );
	QueuedChanges changes;
	ASSERT_GT( changes.Id, 0 );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	EXPECT_EQ( 0, changes.Listener.Missed.load() );
	{
		NoDescriptorsLeft exhausted;
		EXPECT_TRUE( renameFile( arriving, changes.Root + "/arrived" ) );
		EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
		EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	}
	EXPECT_LT( 0, changes.Listener.Missed.load() );
	// The directory itself is known to be one, and its entries are reported.
	EXPECT_TRUE( changes.reportsIn( "/arrived", "file" ) );
}

// The same for the tree of a new registration, once it is watched.
UTEST( HaikuNodeMonitor, ReportsThatARegistrationCannotBeDiscovered ) {
	if ( useGeneric )
		return;
	const std::string tree = getTemporaryDirectory() + "_undiscovered";
	removeDirectory( tree );
	ASSERT_TRUE( createDirectory( tree ) );
	ASSERT_TRUE( createDirectory( tree + "/sub" ) );
	{
		AddListener listener;
		efsw::FileWatcher watcher( false, 50 );
		efsw::WatchID id;
		{
			NoDescriptorsLeft exhausted;
			id = watcher.addWatch( tree, &listener, true );
		}
		watcher.watch();
		if ( id > 0 ) {
			EXPECT_TRUE( waitForPending( listener, tree ) );
			EXPECT_EQ( 1, listener.Missed.load() );
		}
	}
	removeDirectory( tree );
}

// Directories that are gone when they are looked at are not a failure.
UTEST( HaikuNodeMonitor, DeletedDirectoriesAreNotMissed ) {
	if ( useGeneric )
		return;
	QueuedChanges changes{ "/kept" };
	ASSERT_GT( changes.Id, 0 );
	for ( int i = 0; i < 20; i++ ) {
		const std::string directory( changes.Root + "/kept/dir" + std::to_string( i ) );
		ASSERT_TRUE( createDirectory( directory ) );
		ASSERT_TRUE( createDirectory( directory + "/sub" ) );
		removeDirectory( directory );
	}
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	EXPECT_EQ( 0, changes.Listener.Missed.load() );
}

// The root of a registration is renamed, and nothing watches the directory that holds it: its
// changes are reported where it is.
UTEST( HaikuNodeMonitor, RenamedRootIsReportedAtItsNewPath ) {
	if ( useGeneric )
		return;
	const std::string base = getTemporaryDirectory() + "_renamed";
	removeDirectory( base );
	for ( const char* directory : { "", "/root", "/root/sub", "/other" } )
		ASSERT_TRUE( createDirectory( base + directory ) );
	{
		AddListener listener;
		efsw::FileWatcher watcher( false, 50 );
		ASSERT_GT( watcher.addWatch( base + "/root", &listener, true ), 0 );
		watcher.watch();
		ASSERT_TRUE( renameFile( base + "/root", base + "/other/renamed" ) );
		EXPECT_TRUE( waitForPending( listener, base + "/other/renamed" ) );
		EXPECT_TRUE( createFile( base + "/other/renamed/sub/file", "x" ) );
		EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "file" ) );
		const std::string expected( base + "/other/renamed/sub/" );
		const std::string reported( listener.directoryOfAdd( "file" ) );
		EXPECT_STREQ( expected.c_str(), reported.c_str() );
		// Another one can take its old path.
		ASSERT_TRUE( createDirectory( base + "/root" ) );
		const efsw::WatchID second = watcher.addWatch( base + "/root", &listener, true );
		EXPECT_GT( second, 0 );
		watcher.removeWatch( second );
		// It can still be removed by the path it was added with.
		watcher.removeWatch( base + "/root" );
		EXPECT_EQ( 0u, watcher.directories().size() );
	}
	removeDirectory( base );
}

// The root of a registration leaves the tree of another one: only the source is covered.
UTEST( HaikuNodeMonitor, RootMovedOutOfAnotherRegistrationIsReportedAtItsNewPath ) {
	if ( useGeneric )
		return;
	const std::string base = getTemporaryDirectory() + "_left";
	removeDirectory( base );
	for ( const char* directory : { "", "/outer", "/outer/holder", "/outer/holder/root" } )
		ASSERT_TRUE( createDirectory( base + directory ) );
	{
		AddListener outer, inner;
		efsw::FileWatcher watcher( false, 50 );
		ASSERT_GT( watcher.addWatch( base + "/outer", &outer, false ), 0 );
		ASSERT_GT( watcher.addWatch( base + "/outer/holder/root", &inner, true ), 0 );
		watcher.watch();
		ASSERT_TRUE( renameFile( base + "/outer/holder", base + "/away" ) );
		EXPECT_TRUE( outer.waitForActions( efsw::Actions::Delete, "holder" ) );
		EXPECT_TRUE( createFile( base + "/away/root/file", "x" ) );
		EXPECT_TRUE( inner.waitForActions( efsw::Actions::Add, "file" ) );
		const std::string expected( base + "/away/root/" );
		const std::string reported( inner.directoryOfAdd( "file" ) );
		EXPECT_STREQ( expected.c_str(), reported.c_str() );
	}
	removeDirectory( base );
}

// The same for the target of a followed link.
UTEST( HaikuNodeMonitor, RenamedLinkTargetIsReportedAtItsNewPath ) {
	if ( useGeneric )
		return;
	RelativeLink link( { "/a" }, "/a/link", "../../target" );
	ASSERT_GT( link.Id, 0 );
	ASSERT_TRUE( link.reports( "/x/target", "before" ) );
	ASSERT_TRUE( renameFile( link.Base + "/x/target", link.Base + "/x/renamed" ) );
	EXPECT_TRUE( link.reports( "/x/renamed", "after" ) );
}

namespace {

// base is watched, not recursively, and base/root/sub by another registration, made before or after
// the first renames. The messages are held until all is done.
struct HeldRenames {
	std::string Base{ getTemporaryDirectory() + "_replaced" };
	std::string Root{ Base + "/root" };
	AddListener Parent, Inner;
	efsw::FileWatcher Owner{ true };
	HeldReader Watcher{ &Owner };
	efsw::WatchID ParentId{ 0 }, InnerId{ 0 };
	std::unique_ptr<SentMessages> Sent;

	HeldRenames() {
		Owner.followSymlinks( true );
		Owner.allowOutOfScopeLinks( true );
		removeDirectory( Base );
		for ( const char* directory : { "", "/root", "/root/sub", "/links" } )
			createDirectory( Base + directory );
		ParentId = Watcher.addWatch( Base, &Parent, false, {} );
		Watcher.hold( true );
		Sent.reset( new SentMessages( Base ) );
	}

	~HeldRenames() {
		Watcher.hold( false );
		Watcher.removeWatch( ParentId );
		Watcher.removeWatch( InnerId );
		removeDirectory( Base );
	}

	bool watchInner( const std::string& directory ) {
		InnerId = Watcher.addWatch( directory, &Inner, true, {} );
		return InnerId > 0;
	}

	// Waits until the system has sent the message.
	bool rename( const char* from, const char* to ) {
		return renameFile( Base + from, Base + to ) && Sent->wait( 1 );
	}

	bool replaceRoot() {
		return createDirectory( Root ) && Sent->wait( 1 ) && createDirectory( Root + "/sub" );
	}

	void handle() {
		Watcher.hold( false );
		Watcher.watch();
	}

	bool reports( const std::string& directory, const std::string& name ) {
		return createFile( directory + "/" + name, "x" ) && reported( directory, name );
	}

	bool reported( const std::string& directory, const std::string& name ) {
		return Inner.waitForActions( efsw::Actions::Add, name ) &&
			   Inner.directoryOfAdd( name ) == directory + "/";
	}
};

} // namespace

// A directory took the path of the one renamed, and is registered before the rename is handled.
UTEST( HaikuNodeMonitor, ReplacementOfARenamedDirectoryKeepsItsPath ) {
	if ( useGeneric )
		return;
	HeldRenames held;
	ASSERT_GT( held.ParentId, 0 );
	ASSERT_TRUE( held.rename( "/root", "/away" ) );
	ASSERT_TRUE( held.replaceRoot() );
	ASSERT_TRUE( held.watchInner( held.Root + "/sub" ) );
	held.handle();
	EXPECT_TRUE( held.Parent.waitForActions( efsw::Actions::Moved, "away" ) );
	EXPECT_TRUE( held.reports( held.Root + "/sub", "file" ) );
}

// The one renamed is renamed again.
UTEST( HaikuNodeMonitor, ReplacementOfADirectoryRenamedTwiceKeepsItsPath ) {
	if ( useGeneric )
		return;
	HeldRenames held;
	ASSERT_TRUE( held.rename( "/root", "/away" ) );
	ASSERT_TRUE( held.rename( "/away", "/further" ) );
	ASSERT_TRUE( held.replaceRoot() );
	ASSERT_TRUE( held.watchInner( held.Root + "/sub" ) );
	held.handle();
	EXPECT_TRUE( held.Parent.waitForActions( efsw::Actions::Moved, "further" ) );
	EXPECT_TRUE( held.reports( held.Root + "/sub", "file" ) );
}

// The replacement is renamed too.
UTEST( HaikuNodeMonitor, ReplacementRenamedAfterItsRegistrationIsReportedAtItsNewPath ) {
	if ( useGeneric )
		return;
	HeldRenames held;
	ASSERT_TRUE( held.rename( "/root", "/away" ) );
	ASSERT_TRUE( held.replaceRoot() );
	ASSERT_TRUE( held.watchInner( held.Root + "/sub" ) );
	ASSERT_TRUE( createFile( held.Root + "/sub/first", "x" ) );
	ASSERT_TRUE( held.rename( "/root", "/second" ) );
	held.handle();
	EXPECT_TRUE( held.reported( held.Root + "/sub", "first" ) );
	EXPECT_TRUE( held.Parent.waitForActions( efsw::Actions::Moved, "second" ) );
	EXPECT_TRUE( held.reports( held.Base + "/second/sub", "file" ) );
}

// What happens between two renames is reported at the path it had then.
UTEST( HaikuNodeMonitor, FileCreatedBeforeTheDirectoryReturnsIsReportedWhereItWas ) {
	if ( useGeneric )
		return;
	HeldRenames held;
	ASSERT_TRUE( held.watchInner( held.Root + "/sub" ) );
	ASSERT_TRUE( held.rename( "/root", "/away" ) );
	ASSERT_TRUE( createFile( held.Base + "/away/sub/between", "x" ) );
	ASSERT_TRUE( held.rename( "/away", "/root" ) );
	held.handle();
	EXPECT_TRUE( held.reported( held.Base + "/away/sub", "between" ) );
	EXPECT_TRUE( held.reports( held.Root + "/sub", "after" ) );
}

// The replacement is the target of a link, followed when its creation is handled: before the
// rename, though it was made after it.
UTEST( HaikuNodeMonitor, ReplacementFollowedThroughALinkKeepsItsPath ) {
	if ( useGeneric )
		return;
	HeldRenames held;
	ASSERT_TRUE( held.watchInner( held.Base + "/links" ) );
	std::filesystem::create_directory_symlink( held.Root + "/sub", held.Base + "/links/link" );
	ASSERT_TRUE( held.rename( "/root", "/away" ) );
	ASSERT_TRUE( held.replaceRoot() );
	held.handle();
	EXPECT_TRUE( held.Parent.waitForActions( efsw::Actions::Moved, "away" ) );
	EXPECT_TRUE( held.reports( held.Root + "/sub", "file" ) );
}

#endif
