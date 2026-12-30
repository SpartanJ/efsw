#include "test_util.hpp"
#include "utest.h"
#include <efsw/FileSystem.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_HAIKU

#include <Looper.h>
#include <NodeMonitor.h>
#include <atomic>
#include <map>
#include <sys/resource.h>
#include <sys/stat.h>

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
	efsw::FileWatcher Watcher;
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

// A registration only receives what happens after it was made, whatever is queued for another
// one that watched its directory before. The thread that reads the messages is suspended, so that
// they are still in its port when the registration is made. This is about entries only: the system
// itself can send the changes of a file's stat later.
UTEST( HaikuNodeMonitor, NewRegistrationIgnoresOlderChanges ) {
	if ( useGeneric )
		return;
	QueuedChanges changes;
	ASSERT_GT( changes.Id, 0 );
	// Before watch(), the only thread besides this one.
	std::vector<thread_id> threads;
	thread_info info;
	int32 cookie = 0;
	while ( get_next_thread_info( B_CURRENT_TEAM, &cookie, &info ) == B_OK )
		if ( info.thread != find_thread( NULL ) )
			threads.push_back( info.thread );
	ASSERT_EQ( 1u, threads.size() );
	ASSERT_EQ( B_OK, suspend_thread( threads[0] ) );
	do {
		snooze( 1000 );
		get_thread_info( threads[0], &info );
	} while ( info.state != B_THREAD_SUSPENDED );
	bool created = true;
	for ( const char* name : { "/first", "/second", "/older" } )
		created = createFile( changes.Root + name, "x" ) && created;
	changes.Watcher.removeWatch( changes.Id );
	changes.Id = changes.Watcher.addWatch( changes.Root, &changes.Listener, true );
	resume_thread( threads[0] );
	EXPECT_TRUE( created );
	ASSERT_GT( changes.Id, 0 );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	EXPECT_EQ( -1, changes.Listener.indexOf( efsw::Actions::Add, "older" ) );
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

// Without monitors left, a registration fails as a whole, and one made before says that it misses
// changes.
UTEST( HaikuNodeMonitor, ReportsThatNoMonitorsAreLeft ) {
	if ( useGeneric )
		return;
	struct rlimit original;
	ASSERT_EQ( 0, getrlimit( RLIMIT_NOVMON, &original ) );
	const std::string tree = getTemporaryDirectory() + "_limited";
	removeDirectory( tree );
	ASSERT_TRUE( createDirectory( tree ) );
	for ( int i = 0; i < 20; i++ )
		ASSERT_TRUE( createDirectory( tree + "/dir" + std::to_string( i ) ) );
	QueuedChanges changes;
	ASSERT_GT( changes.Id, 0 );
	changes.Watcher.watch();
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	EXPECT_EQ( 0, changes.Listener.Missed.load() );

	// The hard limit cannot be lowered: uses up all it allows, with nodes that do not exist.
	struct rlimit raised( original );
	raised.rlim_cur = raised.rlim_max;
	ASSERT_EQ( 0, setrlimit( RLIMIT_NOVMON, &raised ) );
	struct stat info;
	ASSERT_EQ( 0, stat( tree.c_str(), &info ) );
	BLooper* other = new BLooper( "other monitors" );
	other->Run();
	status_t status = B_OK;
	rlim_t used = 0;
	for ( ; status == B_OK && used <= raised.rlim_max; used++ ) {
		node_ref node;
		node.device = info.st_dev;
		node.node = ( static_cast<ino_t>( 1 ) << 40 ) + used;
		status = watch_node( &node, B_WATCH_DIRECTORY, other );
	}

	const efsw::WatchID failed = changes.Watcher.addWatch( tree, &changes.Listener, true );
	renameFile( tree, changes.Root + "/tree" );
	// Its marker is a directory too, reported although it has no monitor.
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	const size_t registrations = changes.Watcher.directories().size();

	stop_watching( other );
	other->Lock();
	other->Quit();
	setrlimit( RLIMIT_NOVMON, &original );
	removeDirectory( tree );
	EXPECT_EQ( B_NO_MEMORY, status );
	EXPECT_EQ( efsw::Errors::WatcherFailed, failed );
	EXPECT_EQ( 1u, registrations );
	EXPECT_LT( 0, changes.Listener.Missed.load() );
	// It works again once there are.
	EXPECT_TRUE( createDirectory( changes.Root + "/later" ) );
	EXPECT_TRUE( waitForPending( changes.Listener, changes.Root ) );
	EXPECT_TRUE( changes.reportsIn( "/later", "file" ) );
}

#endif
