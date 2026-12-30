#include "test_util.hpp"
#include "utest.h"
#include <efsw/FileWatcherGeneric.hpp>
#include <efsw/WatcherGeneric.hpp>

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
