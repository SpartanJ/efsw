#include "test_util.hpp"
#include "utest.h"
#include <algorithm>
#include <efsw/FileWatcherGeneric.hpp>
#include <efsw/WatcherGeneric.hpp>
#include <set>

using namespace efsw_test;

namespace {

class RemoveArrivalListener : public TestListener {
  public:
	std::string Arrival;
	std::string Renamed;

	void handleFileAction( efsw::WatchID id, const std::string& directory,
						   const std::string& filename, efsw::Action action,
						   const std::string& oldFilename ) override {
		TestListener::handleFileAction( id, directory, filename, action, oldFilename );
		if ( action == efsw::Actions::Add && filename == "trigger" ) {
			if ( Renamed.empty() )
				removeDirectory( Arrival );
			else
				renameFile( Arrival, Renamed );
		}
	}
};

/// Puts another directory, with an entry of the same name, where the parent found one gone,
/// before the gone directory's watch is dropped.
class ReplacingWatcher : public efsw::WatcherGeneric {
  public:
	using efsw::WatcherGeneric::WatcherGeneric;
	std::string Gone;
	std::string Replacement;

	void handleAction( const std::string& directory, const std::string& filename,
					   efsw::Action action, const std::string& oldFilename,
					   const efsw::FileInfo& fileInfo ) override {
		if ( action == efsw::Actions::Delete && filename == "gone" && !Replacement.empty() ) {
			renameFile( Replacement, Gone );
			Replacement.clear();
		}
		efsw::WatcherGeneric::handleAction( directory, filename, action, oldFilename, fileInfo );
	}
};

} // namespace

// A directory found gone took what was in it along: its entries are reported deleted even when
// another directory took its name, with entries of the same names, before they were.
UTEST( GenericSnapshotRaces, GoneDirectoryReportsItsEntriesWhenReplaced ) {
	const std::string root = getTemporaryDirectory() + "_generic_gone_replaced";
	const std::string outside = getTemporaryDirectory() + "_generic_gone_replaced_out";
	for ( const std::string& dir : { root, root + "/gone", outside, outside + "/gone" } )
		ASSERT_TRUE( createDirectory( dir ) );
	ASSERT_TRUE( createFile( root + "/gone/inside", "x" ) );
	ASSERT_TRUE( createFile( outside + "/gone/inside", "y" ) );
	TestListener listener;
	{
		efsw::FileWatcher owner( true );
		efsw::FileWatcherGeneric backend( &owner, 100 );
		ReplacingWatcher watch( 1, root, &listener, &backend, true );
		watch.Gone = root + "/gone";
		watch.Replacement = outside + "/gone";
		ASSERT_TRUE( renameFile( root + "/gone", outside + "/moved" ) );
		watch.watch();
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Delete, "gone" ) );
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Delete, "inside" ) );
	}
	removeDirectory( root );
	removeDirectory( outside );
}

// DirectorySnapshot already captured the arrival when the trigger's callback deletes it.
// Discovery must not discard its Add while keeping it in the snapshot for the next Delete.
UTEST( GenericSnapshotRaces, RemovedArrivalStillReportsAddBeforeDelete ) {
	const std::string root = getTemporaryDirectory() + "_generic_arrival_removed";
	ASSERT_TRUE( createDirectory( root ) );
	RemoveArrivalListener listener;
	listener.Arrival = root + "/arrival";
	{
		efsw::FileWatcher owner( true );
		efsw::FileWatcherGeneric backend( &owner, 100 );
		efsw::WatcherGeneric watch( 1, root, &listener, &backend, false );
		ASSERT_TRUE( createDirectory( listener.Arrival ) );
		ASSERT_TRUE( createFile( root + "/trigger", "x" ) );
		watch.watch();
		watch.watch();
		const auto events = listener.getEvents();
		ASSERT_EQ( 3u, events.size() );
		EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Add, "trigger" ) );
		EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Add, "arrival" ) );
		EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Delete, "arrival" ) );
	}
	removeDirectory( root );
}

UTEST( GenericSnapshotRaces, RenamedArrivalStillReportsAddBeforeMove ) {
	const std::string root = getTemporaryDirectory() + "_generic_arrival_renamed";
	ASSERT_TRUE( createDirectory( root ) );
	RemoveArrivalListener listener;
	listener.Arrival = root + "/arrival";
	listener.Renamed = root + "/renamed";
	{
		efsw::FileWatcher owner( true );
		efsw::FileWatcherGeneric backend( &owner, 100 );
		efsw::WatcherGeneric watch( 1, root, &listener, &backend, false );
		ASSERT_TRUE( createDirectory( listener.Arrival ) );
		ASSERT_TRUE( createFile( root + "/trigger", "x" ) );
		watch.watch();
		watch.watch();
		const auto events = listener.getEvents();
		ASSERT_EQ( 3u, events.size() );
		EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Add, "trigger" ) );
		EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Add, "arrival" ) );
		EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Moved, "renamed" ) );
		EXPECT_STREQ( "arrival", std::get<2>( events.back() ).c_str() );
	}
	removeDirectory( root );
}

// A recursive watch has a directory in its snapshot without watching inside it: here another
// registration watches it, as when a scan finds an arrival renamed before it is watched. Renamed
// out of that registration's path, the directory must be watched at its new name, or nothing
// that happens inside it is reported.
UTEST( GenericSnapshotRaces, RenamedUnwatchedDirectoryIsWatchedAtItsNewName ) {
	const std::string root = getTemporaryDirectory() + "_generic_unwatched_renamed";
	ASSERT_TRUE( createDirectory( root ) );
	TestListener listener, other;
	{
		efsw::FileWatcher owner( true );
		efsw::FileWatcherGeneric backend( &owner, 100 );
		efsw::WatcherGeneric watch( 1, root, &listener, &backend, true );
		ASSERT_TRUE( createDirectory( root + "/arrival" ) );
		ASSERT_TRUE( backend.addWatch( root + "/arrival", &other, false, {} ) > 0 );
		watch.watch();
		ASSERT_TRUE( renameFile( root + "/arrival", root + "/renamed" ) );
		watch.watch();
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "renamed" ) );
		ASSERT_TRUE( createFile( root + "/renamed/inside", "x" ) );
		watch.watch();
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "inside" ) );
	}
	removeDirectory( root );
}

// Scan the intermediate registration before the file reaches the arriving tree. Its matched
// move reports the intermediate path, not the different one that the tree's first scan saves.
UTEST( GenericSnapshotRaces, FilePassesThroughAnotherWatchBeforeEnteringAnArrivingTree ) {
	const std::string root = getTemporaryDirectory() + "_generic_intermediate_arrival";
	for ( const std::string& dir : { root, root + "/first", root + "/second", root + "/third",
									 root + "/fourth", root + "/fourth/tree" } )
		ASSERT_TRUE( createDirectory( dir ) );
	ASSERT_TRUE( createFile( root + "/first/g", "x" ) );
	ASSERT_TRUE( createFile( root + "/fourth/tree/unchanged", "x" ) );
	TestListener listener;
	{
		efsw::FileWatcher owner( true );
		efsw::FileWatcherGeneric backend( &owner, 100 );
		efsw::FileActionBatch batch;
		efsw::WatcherGeneric first( 1, root + "/first", &listener, &backend, true, true );
		efsw::WatcherGeneric second( 2, root + "/second", &listener, &backend, true, true );
		efsw::WatcherGeneric third( 3, root + "/third", &listener, &backend, true, true );
		efsw::WatcherGeneric fourth( 4, root + "/fourth", &listener, &backend, true, true );
		for ( auto* watch : { &first, &second, &third, &fourth } )
			watch->SharedActionBatch = &batch;
		auto scan = [&]( efsw::WatcherGeneric& watch ) {
			watch.watch();
			batch.scanned( &watch );
		};
		ASSERT_TRUE( renameFile( root + "/fourth/tree", root + "/third/tree" ) );
		ASSERT_TRUE( renameFile( root + "/first/g", root + "/second/g" ) );
		batch.beginPass();
		scan( first );
		scan( second );
		ASSERT_TRUE( renameFile( root + "/second/g", root + "/third/tree/arrived" ) );
		scan( third );
		scan( fourth );
		batch.finishPass();
		ASSERT_EQ( 3u, listener.getEventCount() );
		EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "g" ) );
		EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "tree" ) );
		EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Add, "arrived" ) );
		for ( int pass = 0; pass < 2; pass++ ) {
			batch.beginPass();
			for ( auto* watch : { &first, &second, &third, &fourth } )
				scan( *watch );
			batch.finishPass();
		}
		EXPECT_EQ( 4u, listener.getEventCount() );
		EXPECT_EQ( 3, listener.indexOf( efsw::Actions::Delete, "g" ) );
	}
	removeDirectory( root );
}

namespace {
/// Replays the events on a set of paths, as a listener keeping a tree would. Paths are kept
/// below the test's root folder, named Root, with '/' separators: efsw reports them resolved,
/// as /private/tmp for /tmp on macOS, and with the platform's separators.
class GenericReplayListener : public efsw::FileWatchListener {
  public:
	std::string Root;
	std::set<std::string> Paths;

	std::string relative( std::string path ) const {
		std::replace( path.begin(), path.end(), '\\', '/' );
		const size_t root = path.find( Root );
		return root == std::string::npos ? path : path.substr( root + Root.size() );
	}

	void handleFileAction( efsw::WatchID, const std::string& dir, const std::string& filename,
						   efsw::Action action, const std::string& oldFilename ) override {
		std::string directory( relative( dir ) );
		if ( !directory.empty() && directory.back() != '/' )
			directory += '/';
		const std::string path( directory + filename );
		if ( efsw::Actions::Add == action ) {
			Paths.insert( path );
		} else if ( efsw::Actions::Delete == action ) {
			erase( path );
		} else if ( efsw::Actions::Moved == action ) {
			const std::string old( relative( oldFilename ) );
			const std::string from(
				old != oldFilename || ( !old.empty() && old[0] == '/' ) ? old : directory + old );
			std::vector<std::string> moved;
			for ( const std::string& known : Paths )
				if ( known == from || 0 == known.compare( 0, from.size() + 1, from + "/" ) )
					moved.push_back( path + known.substr( from.size() ) );
			erase( from );
			Paths.insert( path );
			Paths.insert( moved.begin(), moved.end() );
		}
	}

  private:
	void erase( const std::string& path ) {
		for ( auto it = Paths.begin(); it != Paths.end(); )
			if ( *it == path || 0 == it->compare( 0, path.size() + 1, path + "/" ) )
				it = Paths.erase( it );
			else
				++it;
	}
};
} // namespace

// A directory arrives in a watch and moves inside it, its watch's events held to the next pass
// by a Delete collected after another watch was scanned. Before that pass, an entry moves within
// the arriving tree, and an entry of a directory scanned before the tree is deleted, which holds
// the watch's later events again. The tree's changes report the entry where it was when the move
// was held, so its move must still be reported on the next pass.
UTEST( GenericSnapshotRaces, EntryMovedInsideAHeldArrivingTreeIsReportedWhereItWent ) {
	const std::string root = getTemporaryDirectory() + "_generic_held_tree_move";
	for ( const std::string& dir :
		  { root, root + "/first", root + "/second", root + "/out", root + "/second/a",
			root + "/second/a/tree", root + "/out/in", root + "/out/in/entry" } )
		ASSERT_TRUE( createDirectory( dir ) );
	ASSERT_TRUE( createFile( root + "/second/gone", "x" ) );
	ASSERT_TRUE( createFile( root + "/second/a/doomed", "x" ) );
	GenericReplayListener listener;
	listener.Root = root.substr( root.rfind( '/' ) + 1 );
	{
		efsw::FileWatcher owner( true );
		efsw::FileWatcherGeneric backend( &owner, 100 );
		efsw::FileActionBatch batch;
		efsw::WatcherGeneric first( 1, root + "/first", &listener, &backend, true, true );
		efsw::WatcherGeneric second( 2, root + "/second", &listener, &backend, true, true );
		for ( auto* watch : { &first, &second } )
			watch->SharedActionBatch = &batch;
		auto pass = [&] {
			batch.beginPass();
			for ( auto* watch : { &first, &second } ) {
				watch->watch();
				batch.scanned( watch );
			}
			batch.finishPass();
		};
		listener.Paths = { "/second/a", "/second/a/tree", "/second/a/doomed", "/second/gone" };
		ASSERT_TRUE( renameFile( root + "/second/gone", root + "/out/gone" ) );
		ASSERT_TRUE( renameFile( root + "/out/in", root + "/second/a/tree/in" ) );
		ASSERT_TRUE( renameFile( root + "/second/a/tree", root + "/second/tree" ) );
		pass();
		ASSERT_TRUE( renameFile( root + "/second/tree/in/entry", root + "/second/tree/entry" ) );
		ASSERT_EQ( 0, std::remove( ( root + "/second/a/doomed" ).c_str() ) );
		for ( int i = 0; i < 4; i++ )
			pass();
	}
	const std::set<std::string> expected = { "/second/a", "/second/tree", "/second/tree/in",
											 "/second/tree/entry" };
	EXPECT_TRUE( expected == listener.Paths );
	removeDirectory( root );
}

// A watch's events are held to the next pass from a Delete collected after another watch was
// scanned, among them a change inside a directory that then leaves for another watch, scanned
// later. The directory's move must not be delivered before the held changes inside it: they
// would name a path the listener was told had moved.
UTEST( GenericSnapshotRaces, DirectoryMoveWaitsForHeldChangesInsideIt ) {
	const std::string root = getTemporaryDirectory() + "_generic_held_source";
	for ( const std::string& dir :
		  { root, root + "/first", root + "/source", root + "/destination", root + "/source/d" } )
		ASSERT_TRUE( createDirectory( dir ) );
	ASSERT_TRUE( createFile( root + "/source/gone", "x" ) );
	GenericReplayListener listener;
	listener.Root = root.substr( root.rfind( '/' ) + 1 );
	{
		efsw::FileWatcher owner( true );
		efsw::FileWatcherGeneric backend( &owner, 100 );
		efsw::FileActionBatch batch;
		efsw::WatcherGeneric first( 1, root + "/first", &listener, &backend, true, true );
		efsw::WatcherGeneric source( 2, root + "/source", &listener, &backend, true, true );
		efsw::WatcherGeneric destination( 3, root + "/destination", &listener, &backend, true,
										  true );
		std::vector<efsw::WatcherGeneric*> watches{ &first, &source, &destination };
		for ( auto* watch : watches )
			watch->SharedActionBatch = &batch;
		auto scan = [&]( efsw::WatcherGeneric& watch ) {
			watch.watch();
			batch.scanned( &watch );
		};
		listener.Paths = { "/source/d", "/source/gone" };
		ASSERT_EQ( 0, std::remove( ( root + "/source/gone" ).c_str() ) );
		ASSERT_TRUE( createFile( root + "/source/d/new", "x" ) );
		batch.beginPass();
		scan( first );
		scan( source );
		ASSERT_TRUE( renameFile( root + "/source/d", root + "/destination/d" ) );
		scan( destination );
		batch.finishPass();
		for ( int i = 0; i < 3; i++ ) {
			batch.beginPass();
			for ( auto* watch : watches )
				scan( *watch );
			batch.finishPass();
		}
	}
	const std::set<std::string> expected = { "/destination/d", "/destination/d/new" };
	EXPECT_TRUE( expected == listener.Paths );
	removeDirectory( root );
}

namespace {

/// Renames a directory away when a file's Add is collected, in the scan that lists both: the
/// directory is then gone before it is watched.
class RenamingArrivalWatcher : public efsw::WatcherGeneric {
  public:
	using efsw::WatcherGeneric::WatcherGeneric;
	std::string Arrival;
	std::string Renamed;

	void handleAction( const std::string& directory, const std::string& filename,
					   efsw::Action action, const std::string& oldFilename,
					   const efsw::FileInfo& fileInfo ) override {
		if ( action == efsw::Actions::Add && filename == "trigger" && !Renamed.empty() ) {
			renameFile( Arrival, Renamed );
			Renamed.clear();
		}
		efsw::WatcherGeneric::handleAction( directory, filename, action, oldFilename, fileInfo );
	}
};

// A directory arrives in a/s and leaves it before it is watched, to where the watch finds it:
// its Delete is not paired as a move, as its tree was never watched. Whether a, unchanged
// itself, was renamed before that Delete was found or not.
void checkUnwatchedArrival( bool parentRenamed, int* utest_result ) {
	const std::string root = getTemporaryDirectory() + "_generic_unwatched_left";
	removeDirectory( root );
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( root + "/a" ) );
	ASSERT_TRUE( createDirectory( root + "/a/s" ) );
	TestListener listener;
	{
		efsw::FileWatcher owner( true );
		efsw::FileWatcherGeneric backend( &owner, 100 );
		efsw::FileActionBatch batch;
		RenamingArrivalWatcher watch( 1, root, &listener, &backend, true, true );
		watch.SharedActionBatch = &batch;
		auto pass = [&]() {
			batch.beginPass();
			watch.watch();
			batch.scanned( &watch );
			batch.finishPass();
		};
		pass();
		ASSERT_TRUE( createDirectory( root + "/a/s/x" ) );
		ASSERT_TRUE( createFile( root + "/a/s/trigger", "x" ) );
		watch.Arrival = root + "/a/s/x";
		watch.Renamed = root + "/c";
		pass();
		EXPECT_TRUE( watch.Renamed.empty() );
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "x" ) );
		listener.clearEvents();
		if ( parentRenamed )
			ASSERT_TRUE( renameFile( root + "/a", root + "/b" ) );
		for ( int i = 0; i < 3; i++ )
			pass();
		if ( parentRenamed )
			EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "b" ) );
		EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Moved, "c" ) );
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Delete, "x" ) );
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "c" ) );
	}
	removeDirectory( root );
}

} // namespace

UTEST( GenericSnapshotRaces, UnwatchedArrivalLeavingIsNotAMove ) {
	checkUnwatchedArrival( false, utest_result );
}

UTEST( GenericSnapshotRaces, UnwatchedArrivalLeavingARenamedDirectoryIsNotAMove ) {
	checkUnwatchedArrival( true, utest_result );
}
