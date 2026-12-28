#include "test_util.hpp"
#include "utest.h"
#include <algorithm>
#include <array>
#include <efsw/FileActionBatch.hpp>
#include <efsw/FileInfo.hpp>
#include <efsw/FileSystem.hpp>
#include <map>
#include <random>
#include <set>

using namespace efsw_test;

namespace {

/// A watch of a polling backend whose scans report scripted events.
class FakeWatch : public efsw::Watcher {
  public:
	struct Pending {
		std::string Directory;
		std::string Filename;
		efsw::Action Action;
		efsw::FileInfo Info;
		/// The old name of a Moved event, in its directory.
		std::string Old;
		/// The ID reported, when not the watch's: kqueue reports each directory with its own.
		efsw::WatchID Id;
		/// A directory's Delete, of one the watch listed without watching inside it.
		bool Untracked;
	};

	efsw::FileActionBatch& Batch;
	/// Identities listed in the watch's snapshot.
	std::set<efsw::FileIdentity> Snapshot;
	/// Events reported by the next scan.
	std::vector<Pending> Next;
	/// Evidence of directory trees that left the watch, given up by the next scan.
	std::vector<std::pair<efsw::FileInfo, std::vector<efsw::FileInfoList>>> GiveUp;
	/// The entries of the trees the watch watches, for collectTree().
	std::vector<efsw::FileInfo> Tree;
	std::vector<efsw::FileInfo> LinkedTree;
	/// Whether the watch watches inside the directories of Tree.
	bool WatchesTrees{ true };
	/// Paths no longer watched after a native rename, even when entries exist elsewhere.
	std::set<std::string> MissingTrees;
	int Scans{ 0 };

	FakeWatch( efsw::WatchID id, efsw::FileActionBatch& batch, efsw::FileWatchListener* listener ) :
		Watcher( id, "", listener, true ), Batch( batch ) {}

	bool collectsSharedActions() const override { return true; }

	bool snapshotHasAny( const std::vector<efsw::FileIdentity>& identities ) const override {
		for ( const efsw::FileIdentity& identity : Snapshot )
			if ( std::binary_search( identities.begin(), identities.end(), identity ) )
				return true;
		return false;
	}

	void watch() override {
		Scans++;
		for ( const Pending& event : Next ) {
			Batch.add( event.Id ? event.Id : ID, event.Directory, event.Filename, event.Action,
					   event.Old, event.Info, Listener, this );
			if ( event.Untracked )
				Batch.markUntracked();
		}
		Next.clear();
		for ( auto& tree : GiveUp )
			Batch.addSourceTree( tree.first, std::move( tree.second ) );
		GiveUp.clear();
	}

	bool collectTree( const std::string& directory,
					  std::vector<const efsw::FileInfo*>* entries ) override {
		if ( !WatchesTrees )
			return false;
		if ( MissingTrees.count( directory ) )
			return false;
		// With or without a final separator, as the backends report directories.
		std::string prefix( directory );
		if ( prefix.empty() || prefix.back() != efsw::FileSystem::getOSSlash() )
			prefix += efsw::FileSystem::getOSSlash();
		for ( const efsw::FileInfo& entry : Tree )
			if ( entries && 0 == entry.Filepath.compare( 0, prefix.size(), prefix ) )
				entries->push_back( &entry );
		// A followed directory symlink contributes snapshots at its resolved target path,
		// which need not be inside the tree being collected.
		if ( entries )
			for ( const efsw::FileInfo& entry : LinkedTree )
				entries->push_back( &entry );
		return true;
	}

	void report( const std::string& directory, const std::string& filename, efsw::Action action,
				 efsw::FileInfo info ) {
		info.Filepath = directory + filename;
		// Paths use the platform separator, as the backends report them.
		for ( char& c : info.Filepath )
			if ( c == '/' )
				c = efsw::FileSystem::getOSSlash();
		Next.push_back( { directory, filename, action, info } );
	}
};

/// The entry with its path set, in the platform's separators, as snapshots list them.
efsw::FileInfo at( efsw::FileInfo info, const std::string& path ) {
	info.Filepath = path;
	for ( char& c : info.Filepath )
		if ( c == '/' )
			c = efsw::FileSystem::getOSSlash();
	return info;
}

/// A real file, so pairing sees a complete filesystem identity.
struct MovedFile {
	std::string Directory;
	efsw::FileInfo Info;
	efsw::FileIdentity Identity;

	bool create() {
		Directory = getTemporaryDirectory();
		if ( !createDirectory( Directory ) || !createFile( Directory + "/file.txt", "content" ) )
			return false;
		Info = efsw::FileInfo( Directory + "/file.txt" );
		Identity = Info.identity();
		return Info.Inode != 0;
	}

	/// Creates another file, or a directory, with its own identity.
	efsw::FileInfo make( const std::string& name, bool directory = false ) {
		std::string path( Directory + "/" + name );
		if ( directory )
			createDirectory( path );
		else
			createFile( path, "content" );
		return efsw::FileInfo( path );
	}

	~MovedFile() {
		if ( !Directory.empty() )
			removeDirectory( Directory );
	}
};

void runPass( efsw::FileActionBatch& batch, const std::vector<FakeWatch*>& watches ) {
	batch.beginPass();
	for ( FakeWatch* watch : watches ) {
		watch->watch();
		batch.scanned( watch );
	}
	batch.finishPass();
}

} // namespace

#define START_BATCH_TEST()                                \
	if ( !efsw::FileInfo::inodeSupported() ) {            \
		UTEST_SKIP( "File identity is not supported." );  \
	}                                                     \
	MovedFile file;                                       \
	ASSERT_TRUE( file.create() );                         \
	efsw::FileActionBatch batch;                          \
	TestListener listener;                                \
	FakeWatch first( 1, batch, &listener );               \
	FakeWatch second( 2, batch, &listener );              \
	FakeWatch third( 3, batch, &listener );               \
	std::vector<FakeWatch*> watches{ &first, &second, &third }

/// Removes a watch from the batch when it receives its first event, as a listener that
/// removes a registration, possibly its own, would.
class RemovingListener : public TestListener {
  public:
	efsw::FileActionBatch* Batch{ NULL };
	efsw::Watcher* Removed{ NULL };

	void handleFileAction( efsw::WatchID id, const std::string& dir, const std::string& filename,
						   efsw::Action action, const std::string& oldFilename = "" ) override {
		TestListener::handleFileAction( id, dir, filename, action, oldFilename );
		if ( Removed ) {
			Batch->forget( Removed );
			Removed = NULL;
		}
	}
};

// The file moved from the first watch to the third after the first was scanned: its snapshot
// still lists the file, so only the first watch is scanned again, and finds the Delete.
UTEST( FileActionBatch, SplitAddRescansOnlyTheSourceWatch ) {
	START_BATCH_TEST();
	first.Snapshot.insert( file.Identity );
	third.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );

	batch.beginPass();
	first.watch();
	batch.scanned( &first );
	// The rename happens here: the next scan of the first watch reports the Delete.
	first.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );
	second.watch();
	batch.scanned( &second );
	third.watch();
	batch.scanned( &third );
	batch.finishPass();

	EXPECT_EQ( 2, first.Scans );
	EXPECT_EQ( 1, second.Scans );
	EXPECT_EQ( 1, third.Scans );
	EXPECT_EQ( 1u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "file.txt" ) );
}

// A watch scanned after the one that collected the Add saw the file already moved, so it is
// not scanned again even if its snapshot lists the identity.
UTEST( FileActionBatch, SplitAddDoesNotRescanLaterWatches ) {
	START_BATCH_TEST();
	third.Snapshot.insert( file.Identity );
	first.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );

	runPass( batch, watches );

	EXPECT_EQ( 1, first.Scans );
	EXPECT_EQ( 1, second.Scans );
	EXPECT_EQ( 1, third.Scans );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Add, "file.txt" ) );
}

// A created file is listed in no snapshot: no watch is scanned again.
UTEST( FileActionBatch, OrdinaryAddDoesNotRescan ) {
	START_BATCH_TEST();
	third.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );

	runPass( batch, watches );

	EXPECT_EQ( 1, first.Scans );
	EXPECT_EQ( 1, second.Scans );
	EXPECT_EQ( 1, third.Scans );
	EXPECT_EQ( 1u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Add, "file.txt" ) );
}

// The file moved from the third watch to the first after the first was scanned: the Delete
// waits for the next pass, where the first watch reports the Add. Later events of the third
// watch wait with it, and nothing is scanned again.
UTEST( FileActionBatch, SplitDeleteWaitsForTheNextPass ) {
	START_BATCH_TEST();
	third.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );
	third.report( "/src/", "later.txt", efsw::Actions::Modified, efsw::FileInfo() );
	second.report( "/other/", "other.txt", efsw::Actions::Modified, efsw::FileInfo() );

	runPass( batch, watches );

	EXPECT_EQ( 1u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Modified, "other.txt" ) );

	first.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );
	runPass( batch, watches );

	EXPECT_EQ( 2, first.Scans );
	EXPECT_EQ( 2, second.Scans );
	EXPECT_EQ( 2, third.Scans );
	EXPECT_EQ( 3u, listener.getEventCount() );
	// The later events of the source watch wait until its move is resolved.
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "file.txt" ) );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Modified, "later.txt" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "file.txt" ) );
}

// A deleted file waits one pass, then is reported, and is not held again.
UTEST( FileActionBatch, OrdinaryDeleteIsDeliveredOnTheNextPass ) {
	START_BATCH_TEST();
	third.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );

	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	runPass( batch, watches );
	EXPECT_EQ( 1u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "file.txt" ) );
	EXPECT_EQ( 2, first.Scans );
}

// No watch was scanned before the first one, so its Delete cannot be split.
UTEST( FileActionBatch, DeleteInFirstWatchIsNotHeld ) {
	START_BATCH_TEST();
	first.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );

	runPass( batch, watches );

	EXPECT_EQ( 1u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "file.txt" ) );
}

// A removed watch's held events are dropped, its listener may be gone.
UTEST( FileActionBatch, ForgetDropsHeldEvents ) {
	START_BATCH_TEST();
	third.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );

	runPass( batch, watches );
	batch.forget( &third );
	runPass( batch, { &first, &second } );

	EXPECT_EQ( 0u, listener.getEventCount() );
}

// An unrelated Delete is held, but the halves of a complete move after it are not: the move is
// reported in its pass.
UTEST( FileActionBatch, HoldKeepsLaterCompleteMove ) {
	START_BATCH_TEST();
	efsw::FileInfo unrelated = file.make( "unrelated.txt" );
	first.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );
	third.report( "/src/", "unrelated.txt", efsw::Actions::Delete, unrelated );
	third.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );

	runPass( batch, watches );
	EXPECT_EQ( 1u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "file.txt" ) );

	runPass( batch, watches );
	EXPECT_EQ( 2u, listener.getEventCount() );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Delete, "unrelated.txt" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "file.txt" ) );
}

UTEST( FileActionBatch, HoldKeepsEarlierCompleteMove ) {
	START_BATCH_TEST();
	efsw::FileInfo unrelated = file.make( "unrelated.txt" );
	first.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );
	third.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );
	third.report( "/src/", "unrelated.txt", efsw::Actions::Delete, unrelated );

	runPass( batch, watches );
	EXPECT_EQ( 1u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "file.txt" ) );

	runPass( batch, watches );
	EXPECT_EQ( 2u, listener.getEventCount() );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Delete, "unrelated.txt" ) );
}

// The events inside a moved directory belong to its Moved event, and are not held either.
UTEST( FileActionBatch, HoldKeepsCompleteDirectoryMove ) {
	START_BATCH_TEST();
	efsw::FileInfo unrelated = file.make( "unrelated.txt" );
	efsw::FileInfo directory = file.make( "dir", true );
	efsw::FileInfo child = file.make( "dir/child.txt" );
	// As in the generic backend: the destination snapshots the directory's contents silently,
	// and the source reports the Delete of each of its entries.
	first.report( "/dst/", "dir", efsw::Actions::Add, directory );
	third.report( "/src/", "unrelated.txt", efsw::Actions::Delete, unrelated );
	third.report( "/src/", "dir", efsw::Actions::Delete, directory );
	third.report( "/src/dir/", "child.txt", efsw::Actions::Delete, child );

	runPass( batch, watches );
	EXPECT_EQ( 1u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "dir" ) );

	runPass( batch, watches );
	EXPECT_EQ( 2u, listener.getEventCount() );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Delete, "unrelated.txt" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "child.txt" ) );
}

// Entries whose names start with a moved directory's name, as dir2, dir-x and dir.txt start with
// dir, are not inside it: their events are their own. '-' and '.' sort before the separator.
UTEST( FileActionBatch, PrefixSiblingsStayOutOfAMovedDirectory ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "dir", true );
	efsw::FileInfo child = file.make( "dir/child.txt" );
	file.make( "dir2", true );
	file.make( "dir-x", true );
	efsw::FileInfo gone2 = file.make( "dir2/gone.txt" );
	efsw::FileInfo goneX = file.make( "dir-x/gone.txt" );
	efsw::FileInfo goneTxt = file.make( "dir.txt" );
	efsw::FileInfo new2 = file.make( "dir2/new.txt" );
	efsw::FileInfo newX = file.make( "dir-x/new.txt" );
	efsw::FileInfo newTxt = file.make( "new.txt" );
	first.report( "/src/", "dir", efsw::Actions::Delete, directory );
	first.report( "/src/dir/", "child.txt", efsw::Actions::Delete, child );
	first.report( "/src/dir2/", "gone2.txt", efsw::Actions::Delete, gone2 );
	first.report( "/src/dir-x/", "goneX.txt", efsw::Actions::Delete, goneX );
	first.report( "/src/", "dir.txt", efsw::Actions::Delete, goneTxt );
	second.report( "/dst/", "dir", efsw::Actions::Add, directory );
	second.report( "/dst/dir/", "child.txt", efsw::Actions::Add, child );
	second.report( "/dst/dir2/", "new2.txt", efsw::Actions::Add, new2 );
	second.report( "/dst/dir-x/", "newX.txt", efsw::Actions::Add, newX );
	second.report( "/dst/", "dir.txt", efsw::Actions::Add, newTxt );

	runPass( batch, watches );
	EXPECT_EQ( 7u, listener.getEventCount() );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "dir" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "child.txt" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Add, "child.txt" ) );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Delete, "gone2.txt" ) );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Delete, "goneX.txt" ) );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Delete, "dir.txt" ) );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "new2.txt" ) );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "newX.txt" ) );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "dir.txt" ) );
}

// A directory moved with a directory inside it, and a file inside that: the whole tree is one
// move, reported by a single Moved event, whatever order the events were collected in.
UTEST( FileActionBatch, NestedDirectoryMoveIsOneMovedEvent ) {
	START_BATCH_TEST();
	efsw::FileInfo outer = file.make( "outer", true );
	efsw::FileInfo inner = file.make( "outer/inner", true );
	efsw::FileInfo leaf = file.make( "outer/inner/leaf.txt" );
	for ( int deepestFirst = 0; deepestFirst < 2; deepestFirst++ ) {
		listener.clearEvents();
		if ( deepestFirst ) {
			first.report( "/src/outer/inner/", "leaf.txt", efsw::Actions::Delete, leaf );
			first.report( "/src/outer/", "inner", efsw::Actions::Delete, inner );
			first.report( "/src/", "outer", efsw::Actions::Delete, outer );
			second.report( "/dst/outer/inner/", "leaf.txt", efsw::Actions::Add, leaf );
			second.report( "/dst/outer/", "inner", efsw::Actions::Add, inner );
			second.report( "/dst/", "outer", efsw::Actions::Add, outer );
		} else {
			first.report( "/src/", "outer", efsw::Actions::Delete, outer );
			first.report( "/src/outer/", "inner", efsw::Actions::Delete, inner );
			first.report( "/src/outer/inner/", "leaf.txt", efsw::Actions::Delete, leaf );
			second.report( "/dst/", "outer", efsw::Actions::Add, outer );
			second.report( "/dst/outer/", "inner", efsw::Actions::Add, inner );
			second.report( "/dst/outer/inner/", "leaf.txt", efsw::Actions::Add, leaf );
		}
		runPass( batch, watches );
		auto events = listener.getEvents();
		EXPECT_EQ( 1u, events.size() );
		EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	}
}

// Entries renamed or relocated inside a directory moved as a whole are moves of their own: the
// directory's Moved event does not report their new names. A renamed directory's contents keep
// their path relative to it, and are reported by its Moved event. An entry moved into the tree
// from elsewhere is a move of its own too.
UTEST( FileActionBatch, RenamesInsideAMovedTreeAreMovesOfTheirOwn ) {
	START_BATCH_TEST();
	efsw::FileInfo outer = file.make( "outer", true );
	efsw::FileInfo inner = file.make( "outer/inner", true );
	efsw::FileInfo leaf = file.make( "outer/inner/leaf.txt" );
	efsw::FileInfo sub = file.make( "outer/sub", true );
	efsw::FileInfo relocated = file.make( "outer/relocated.txt" );
	efsw::FileInfo renamed = file.make( "outer/renamed.txt" );
	efsw::FileInfo kept = file.make( "outer/kept.txt" );
	efsw::FileInfo elsewhere = file.make( "elsewhere.txt" );
	for ( int deepestFirst = 0; deepestFirst < 2; deepestFirst++ ) {
		listener.clearEvents();
		std::vector<std::pair<std::string, std::string>> sources{
			{ "/src/", "outer" },
			{ "/src/outer/", "inner" },
			{ "/src/outer/inner/", "leaf.txt" },
			{ "/src/outer/", "sub" },
			{ "/src/outer/", "relocated.txt" },
			{ "/src/outer/", "renamed.txt" },
			{ "/src/outer/", "kept.txt" },
			{ "/src/", "elsewhere.txt" } };
		std::vector<std::pair<std::string, std::string>> destinations{
			{ "/dst/", "outer" },
			{ "/dst/outer/", "inner2" },
			{ "/dst/outer/inner2/", "leaf.txt" },
			{ "/dst/outer/", "sub" },
			{ "/dst/outer/sub/", "relocated.txt" },
			{ "/dst/outer/", "renamed2.txt" },
			{ "/dst/outer/", "kept.txt" },
			{ "/dst/outer/", "elsewhere.txt" } };
		std::vector<efsw::FileInfo> infos{ outer,	  inner,   leaf, sub,
										   relocated, renamed, kept, elsewhere };
		for ( size_t n = 0; n < infos.size(); n++ ) {
			size_t i = deepestFirst ? infos.size() - 1 - n : n;
			first.report( sources[i].first, sources[i].second, efsw::Actions::Delete, infos[i] );
		}
		for ( size_t n = 0; n < infos.size(); n++ ) {
			size_t i = deepestFirst ? infos.size() - 1 - n : n;
			second.report( destinations[i].first, destinations[i].second, efsw::Actions::Add,
						   infos[i] );
		}
		runPass( batch, watches );

		auto events = listener.getEvents();
		EXPECT_EQ( 5u, events.size() );
		for ( const auto& event : events )
			EXPECT_EQ( efsw::Actions::Moved, std::get<0>( event ) );
		// The enclosing move comes first: the others happened in its new tree.
		EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "outer" ) );
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "inner2" ) );
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "relocated.txt" ) );
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "renamed2.txt" ) );
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "elsewhere.txt" ) );
		// From where the directory's Moved event put it.
		std::string innerSource( "/dst/outer/inner" );
		std::replace( innerSource.begin(), innerSource.end(), '/', efsw::FileSystem::getOSSlash() );
		EXPECT_TRUE( listener.checkEvent( efsw::Actions::Moved, "inner2", innerSource ) );
	}
}

namespace {

/// A directory moved with a directory renamed inside it and a file modified there, collected
/// deepest first, as a backend that scans deeper directories first collects them.
/// @param removal 0: none. 1: the destination's listener removes the source registration on
/// its first event. 2: an earlier registration's listener removes the destination's.
void runNestedOrder( int removal, MovedFile& file, int* utest_result ) {
	efsw::FileActionBatch batch;
	TestListener sourceListener;
	RemovingListener destinationListener;
	RemovingListener earlierListener;
	FakeWatch earlier( 3, batch, &earlierListener );
	FakeWatch source( 1, batch, &sourceListener );
	FakeWatch destination( 2, batch, &destinationListener );
	if ( removal == 1 ) {
		destinationListener.Batch = &batch;
		destinationListener.Removed = &source;
	} else if ( removal == 2 ) {
		earlierListener.Batch = &batch;
		earlierListener.Removed = &destination;
	}
	const std::string tag = std::to_string( removal );
	efsw::FileInfo outer = file.make( "outer" + tag, true );
	efsw::FileInfo inner = file.make( "outer" + tag + "/inner", true );
	efsw::FileInfo leaf = file.make( "outer" + tag + "/inner/leaf.txt" );
	efsw::FileInfo unrelated = file.make( "unrelated" + tag + ".txt" );

	earlier.report( "/other/", "unrelated.txt", efsw::Actions::Add, unrelated );
	source.report( "/src/outer/inner/", "leaf.txt", efsw::Actions::Delete, leaf );
	source.report( "/src/outer/", "inner", efsw::Actions::Delete, inner );
	source.report( "/src/", "outer", efsw::Actions::Delete, outer );
	destination.report( "/dst/outer/inner2/", "leaf.txt", efsw::Actions::Add, leaf );
	destination.report( "/dst/outer/inner2/", "leaf.txt", efsw::Actions::Modified, leaf );
	destination.report( "/dst/outer/", "inner2", efsw::Actions::Add, inner );
	destination.report( "/dst/", "outer", efsw::Actions::Add, outer );
	runPass( batch, { &earlier, &source, &destination } );

	if ( removal == 2 ) {
		// The moves fell apart with their destination: the source gets its own events, in order.
		EXPECT_EQ( 0u, destinationListener.getEventCount() );
		auto events = sourceListener.getEvents();
		ASSERT_EQ( 3u, events.size() );
		EXPECT_TRUE( std::get<1>( events[0] ) == "leaf.txt" );
		EXPECT_TRUE( std::get<1>( events[1] ) == "inner" );
		EXPECT_TRUE( std::get<1>( events[2] ) == "outer" );
		for ( const auto& event : events )
			EXPECT_EQ( efsw::Actions::Delete, std::get<0>( event ) );
		return;
	}
	EXPECT_EQ( 0u, sourceListener.getEventCount() );
	auto events = destinationListener.getEvents();
	ASSERT_EQ( 3u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "outer" );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[1] ) );
	EXPECT_TRUE( std::get<1>( events[1] ) == "inner2" );
	EXPECT_EQ( efsw::Actions::Modified, std::get<0>( events[2] ) );
	EXPECT_TRUE( std::get<1>( events[2] ) == "leaf.txt" );
}

} // namespace

// Events in a moved directory's new tree are delivered after its Moved event, and those in a
// directory moved inside it after that one's, however they were collected, also when a
// listener removes the source or the destination registration during delivery.
UTEST( FileActionBatch, NestedEventsFollowTheirEnclosingMove ) {
	START_BATCH_TEST();
	(void)watches;
	runNestedOrder( 0, file, utest_result );
	runNestedOrder( 1, file, utest_result );
	runNestedOrder( 2, file, utest_result );
}

// A complete move whose destination comes after a held event of its watch is held with it:
// its Moved event must not overtake the Add of its new parent directory.
UTEST( FileActionBatch, HeldDestinationHoldsCompleteMove ) {
	START_BATCH_TEST();
	TestListener secondListener;
	second.Listener = &secondListener;
	efsw::FileInfo unrelated = file.make( "unrelated.txt" );
	efsw::FileInfo parent = file.make( "newparent", true );
	first.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );
	second.report( "/dst/", "unrelated.txt", efsw::Actions::Delete, unrelated );
	second.report( "/dst/", "newparent", efsw::Actions::Add, parent );
	second.report( "/dst/newparent/", "file.txt", efsw::Actions::Add, file.Info );

	runPass( batch, watches );
	EXPECT_EQ( 0u, secondListener.getEventCount() );
	EXPECT_EQ( 0u, listener.getEventCount() );

	runPass( batch, watches );
	EXPECT_EQ( 3u, secondListener.getEventCount() );
	EXPECT_EQ( 0, secondListener.indexOf( efsw::Actions::Delete, "unrelated.txt" ) );
	EXPECT_EQ( 1, secondListener.indexOf( efsw::Actions::Add, "newparent" ) );
	EXPECT_EQ( 2, secondListener.indexOf( efsw::Actions::Moved, "file.txt" ) );
	EXPECT_EQ( 0u, listener.getEventCount() );
}

// A listener removes another registration while held events are delivered: the removed
// registration's events, already released into the batch, are not delivered.
UTEST( FileActionBatch, RemovingAnotherWatchCancelsReleasedEvents ) {
	START_BATCH_TEST();
	RemovingListener secondListener;
	TestListener thirdListener;
	second.Listener = &secondListener;
	third.Listener = &thirdListener;
	secondListener.Batch = &batch;
	secondListener.Removed = &third;
	second.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );
	third.report( "/other/", "unrelated.txt", efsw::Actions::Delete, file.make( "unrelated.txt" ) );

	runPass( batch, watches );
	EXPECT_EQ( 0u, secondListener.getEventCount() );

	runPass( batch, { &first, &second } );
	EXPECT_EQ( 1u, secondListener.getEventCount() );
	EXPECT_EQ( 0u, thirdListener.getEventCount() );
}

// The same, for events collected in the pass being delivered.
UTEST( FileActionBatch, RemovingAnotherWatchCancelsCollectedEvents ) {
	START_BATCH_TEST();
	RemovingListener firstListener;
	TestListener thirdListener;
	first.Listener = &firstListener;
	third.Listener = &thirdListener;
	firstListener.Batch = &batch;
	firstListener.Removed = &third;
	first.report( "/a/", "a.txt", efsw::Actions::Modified, efsw::FileInfo() );
	third.report( "/c/", "c.txt", efsw::Actions::Modified, efsw::FileInfo() );

	runPass( batch, watches );
	EXPECT_EQ( 1u, firstListener.getEventCount() );
	EXPECT_EQ( 0u, thirdListener.getEventCount() );
}

// A listener removes its own registration: its later events are not delivered.
UTEST( FileActionBatch, RemovingOwnWatchCancelsLaterEvents ) {
	START_BATCH_TEST();
	RemovingListener secondListener;
	second.Listener = &secondListener;
	secondListener.Batch = &batch;
	secondListener.Removed = &second;
	second.report( "/b/", "one.txt", efsw::Actions::Modified, efsw::FileInfo() );
	second.report( "/b/", "two.txt", efsw::Actions::Modified, efsw::FileInfo() );
	third.report( "/c/", "c.txt", efsw::Actions::Modified, efsw::FileInfo() );

	runPass( batch, watches );
	EXPECT_EQ( 1u, secondListener.getEventCount() );
	EXPECT_EQ( 1u, listener.getEventCount() );
}

// A watch removed while its own scan is still collecting: the events it already collected are
// canceled, though its scan has not ended yet.
UTEST( FileActionBatch, ForgetCancelsEventsOfAScanInProgress ) {
	START_BATCH_TEST();
	first.report( "/a/", "a.txt", efsw::Actions::Modified, efsw::FileInfo() );
	second.report( "/b/", "b.txt", efsw::Actions::Modified, efsw::FileInfo() );

	batch.beginPass();
	first.watch();
	batch.forget( &first );
	batch.scanned( &first );
	second.watch();
	batch.scanned( &second );
	third.watch();
	batch.scanned( &third );
	batch.finishPass();

	EXPECT_EQ( 1u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Modified, "b.txt" ) );
}

namespace {

/// Runs a pass where a listener removes the destination of a complete move during delivery.
/// @param removerFirst Whether the remover's event comes before the move's Delete.
void runCanceledDestination( bool removerFirst, MovedFile& file, int* utest_result ) {
	efsw::FileActionBatch batch;
	TestListener sourceListener;
	TestListener destinationListener;
	RemovingListener removerListener;
	FakeWatch source( 1, batch, &sourceListener );
	FakeWatch remover( 2, batch, &removerListener );
	FakeWatch destination( 3, batch, &destinationListener );
	removerListener.Batch = &batch;
	removerListener.Removed = &destination;

	efsw::FileInfo directory = file.make( "dir", true );
	efsw::FileInfo child = file.make( "dir/child.txt" );
	source.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );
	source.report( "/src/", "dir", efsw::Actions::Delete, directory );
	source.report( "/src/dir/", "child.txt", efsw::Actions::Delete, child );
	remover.report( "/other/", "other.txt", efsw::Actions::Modified, efsw::FileInfo() );
	destination.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );
	destination.report( "/dst/", "dir", efsw::Actions::Add, directory );

	if ( removerFirst )
		runPass( batch, { &remover, &source, &destination } );
	else
		runPass( batch, { &source, &remover, &destination } );

	// The source still gets its Deletes, including the one inside the moved directory; the
	// removed destination gets nothing.
	EXPECT_EQ( 3u, sourceListener.getEventCount() );
	EXPECT_NE( -1, sourceListener.indexOf( efsw::Actions::Delete, "file.txt" ) );
	EXPECT_NE( -1, sourceListener.indexOf( efsw::Actions::Delete, "dir" ) );
	EXPECT_NE( -1, sourceListener.indexOf( efsw::Actions::Delete, "child.txt" ) );
	EXPECT_EQ( 0u, destinationListener.getEventCount() );
}

} // namespace

// A listener removes the destination of a move that the batch already matched: the move
// falls apart, and the source, still registered, gets its Deletes. Both orders of the remover
// and the source in the batch.
UTEST( FileActionBatch, CanceledDestinationReleasesTheSourceDeletes ) {
	START_BATCH_TEST();
	(void)watches;
	runCanceledDestination( true, file, utest_result );
	runCanceledDestination( false, file, utest_result );
}

// A listener removes the source of a matched move: the move happened while both were
// registered, so the destination still gets its Moved, and the source nothing more.
UTEST( FileActionBatch, CanceledSourceStillDeliversTheMove ) {
	START_BATCH_TEST();
	TestListener sourceListener;
	TestListener destinationListener;
	RemovingListener removerListener;
	first.Listener = &removerListener;
	second.Listener = &sourceListener;
	third.Listener = &destinationListener;
	removerListener.Batch = &batch;
	removerListener.Removed = &second;
	first.report( "/other/", "other.txt", efsw::Actions::Modified, efsw::FileInfo() );
	second.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );
	third.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );

	runPass( batch, watches );

	EXPECT_EQ( 0u, sourceListener.getEventCount() );
	EXPECT_EQ( 1u, destinationListener.getEventCount() );
	EXPECT_EQ( 0, destinationListener.indexOf( efsw::Actions::Moved, "file.txt" ) );
}

namespace {

/// A source watch deletes file.txt, moved to the destination watch, then gets a new file at
/// the same path, with another identity. A listener removes the destination during delivery.
void runSourcePathReuse( bool heldDelete, MovedFile& file, int* utest_result ) {
	efsw::FileActionBatch batch;
	TestListener sourceListener;
	TestListener destinationListener;
	RemovingListener removerListener;
	FakeWatch remover( 1, batch, &removerListener );
	FakeWatch source( 2, batch, &sourceListener );
	FakeWatch destination( 3, batch, &destinationListener );
	removerListener.Batch = &batch;
	removerListener.Removed = &destination;
	efsw::FileInfo replacement = file.make( heldDelete ? "replacement1.txt" : "replacement2.txt" );

	source.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );
	if ( heldDelete ) {
		// The Delete waits for the next pass, where everything else happens.
		runPass( batch, { &remover, &source, &destination } );
		EXPECT_EQ( 0u, sourceListener.getEventCount() );
	}
	remover.report( "/other/", "other.txt", efsw::Actions::Modified, efsw::FileInfo() );
	source.report( "/src/", "file.txt", efsw::Actions::Add, replacement );
	destination.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );
	if ( heldDelete )
		runPass( batch, { &remover, &source, &destination } );
	else
		runPass( batch, { &source, &remover, &destination } );

	// The source sees the original file go, then the new one come.
	auto events = sourceListener.getEvents();
	ASSERT_EQ( 2u, events.size() );
	EXPECT_EQ( efsw::Actions::Delete, std::get<0>( events[0] ) );
	EXPECT_EQ( efsw::Actions::Add, std::get<0>( events[1] ) );
	EXPECT_EQ( 0u, destinationListener.getEventCount() );
}

} // namespace

// The move falls apart after its source Delete was skipped: the Delete is delivered before the
// later events of its watch, so a new file at the same path is not reported as deleted. With
// the Delete held from the previous pass, and within one pass.
UTEST( FileActionBatch, BrokenMoveKeepsTheSourceOrder ) {
	START_BATCH_TEST();
	(void)watches;
	runSourcePathReuse( true, file, utest_result );
	runSourcePathReuse( false, file, utest_result );
}

// The same with the move intact: the destination gets the Moved, and the source the new file,
// once the move is resolved.
UTEST( FileActionBatch, IntactMoveReleasesTheLaterSourceEvents ) {
	START_BATCH_TEST();
	TestListener sourceListener;
	TestListener destinationListener;
	first.Listener = &sourceListener;
	third.Listener = &destinationListener;
	efsw::FileInfo replacement = file.make( "replacement.txt" );
	first.report( "/src/", "file.txt", efsw::Actions::Delete, file.Info );
	first.report( "/src/", "file.txt", efsw::Actions::Add, replacement );
	second.report( "/other/", "other.txt", efsw::Actions::Modified, efsw::FileInfo() );
	third.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );

	runPass( batch, watches );

	auto events = sourceListener.getEvents();
	ASSERT_EQ( 1u, events.size() );
	EXPECT_EQ( efsw::Actions::Add, std::get<0>( events[0] ) );
	EXPECT_EQ( 1u, destinationListener.getEventCount() );
	EXPECT_EQ( 0, destinationListener.indexOf( efsw::Actions::Moved, "file.txt" ) );
	EXPECT_EQ( 1u, listener.getEventCount() );
}

namespace {

/// Crossed moves between two watches in one pass: one file from A to B, another from B to A.
/// Each watch's events wait for the other's move, so the moves are delivered as ordinary
/// events. @param cancel Whether A's listener removes B on its first event.
/// @param reuse Whether A gets a new file at the path the first file left.
/// @param directory Whether the first moved entry is a directory with a file inside.
void runCrossedMoves( bool cancel, bool reuse, bool directory, MovedFile& file,
					  int* utest_result ) {
	efsw::FileActionBatch batch;
	RemovingListener aListener;
	TestListener bListener;
	FakeWatch a( 1, batch, &aListener );
	FakeWatch b( 2, batch, &bListener );
	if ( cancel ) {
		aListener.Batch = &batch;
		aListener.Removed = &b;
	}
	const std::string tag =
		std::to_string( cancel ) + std::to_string( reuse ) + std::to_string( directory );
	efsw::FileInfo first = directory ? file.make( "dir" + tag, true ) : file.Info;
	efsw::FileInfo child = file.make( directory ? "dir" + tag + "/child.txt" : "child" + tag );
	efsw::FileInfo second = file.make( "second" + tag + ".txt" );
	efsw::FileInfo replacement = file.make( "replacement" + tag + ".txt" );

	a.report( "/A/", "a", efsw::Actions::Delete, first );
	if ( directory )
		a.report( "/A/a/", "child.txt", efsw::Actions::Delete, child );
	if ( reuse )
		a.report( "/A/", "a", efsw::Actions::Add, replacement );
	a.report( "/A/", "b", efsw::Actions::Add, second );
	b.report( "/B/", "b", efsw::Actions::Delete, second );
	b.report( "/B/", "a", efsw::Actions::Add, first );
	runPass( batch, { &a, &b } );

	// A gets every event of its own, in order: nothing is lost to the removal of B.
	std::vector<std::pair<efsw::Action, std::string>> expected;
	expected.push_back( { efsw::Actions::Delete, "a" } );
	if ( directory )
		expected.push_back( { efsw::Actions::Delete, "child.txt" } );
	if ( reuse )
		expected.push_back( { efsw::Actions::Add, "a" } );
	expected.push_back( { efsw::Actions::Add, "b" } );
	auto events = aListener.getEvents();
	ASSERT_EQ( expected.size(), events.size() );
	for ( size_t i = 0; i < expected.size(); i++ ) {
		EXPECT_EQ( expected[i].first, std::get<0>( events[i] ) );
		EXPECT_TRUE( expected[i].second == std::get<1>( events[i] ) );
	}

	if ( cancel ) {
		EXPECT_EQ( 0u, bListener.getEventCount() );
	} else {
		auto bEvents = bListener.getEvents();
		ASSERT_EQ( 2u, bEvents.size() );
		EXPECT_EQ( efsw::Actions::Delete, std::get<0>( bEvents[0] ) );
		EXPECT_EQ( efsw::Actions::Add, std::get<0>( bEvents[1] ) );
	}
}

} // namespace

UTEST( FileActionBatch, CrossedMovesAreDeliveredAsOrdinaryEvents ) {
	START_BATCH_TEST();
	(void)watches;
	runCrossedMoves( false, false, false, file, utest_result );
	runCrossedMoves( false, true, false, file, utest_result );
	runCrossedMoves( false, false, true, file, utest_result );
}

UTEST( FileActionBatch, CrossedMovesKeepSourceEventsWhenTheOtherWatchIsRemoved ) {
	START_BATCH_TEST();
	(void)watches;
	runCrossedMoves( true, false, false, file, utest_result );
	runCrossedMoves( true, true, false, file, utest_result );
	runCrossedMoves( true, false, true, file, utest_result );
}

namespace {

/// A directory tree moved from the first watch to the second, which has evidence of it on both
/// ends: the first watch gives up the snapshots of its tree, and the second watches the tree.
struct MovedTree {
	efsw::FileInfo Outer;
	std::vector<efsw::FileInfoList> Before;

	explicit MovedTree( MovedFile& file ) { Outer = file.make( "outer", true ); }

	/// An entry of the tree before the move, by its path below outer.
	void was( const efsw::FileInfo& info, const std::string& relative ) {
		if ( Before.empty() )
			Before.emplace_back();
		Before[0].push_back( at( info, "/src/outer/" + relative ) );
	}

	/// An entry of the tree after the move, as the destination's snapshots list it.
	void is( FakeWatch& destination, const efsw::FileInfo& info, const std::string& relative ) {
		destination.Tree.push_back( at( info, "/dst/outer/" + relative ) );
	}

	void move( FakeWatch& source, FakeWatch& destination ) {
		source.report( "/src/", "outer", efsw::Actions::Delete, Outer );
		source.GiveUp.emplace_back( at( Outer, "/src/outer" ), std::move( Before ) );
		destination.report( "/dst/", "outer", efsw::Actions::Add, Outer );
	}
};

std::string slashes( std::string path ) {
	for ( char& c : path )
		if ( c == '/' )
			c = efsw::FileSystem::getOSSlash();
	return path;
}

} // namespace

// A directory tree moved as a whole: one Moved event, and nothing for the entries it kept.
UTEST( FileActionBatch, UnchangedTreeIsOneMovedEvent ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo inner = file.make( "outer/inner", true );
	efsw::FileInfo leaf = file.make( "outer/inner/leaf.txt" );
	efsw::FileInfo top = file.make( "outer/top.txt" );
	tree.was( inner, "inner" );
	tree.was( leaf, "inner/leaf.txt" );
	tree.was( top, "top.txt" );
	tree.is( second, inner, "inner" );
	tree.is( second, leaf, "inner/leaf.txt" );
	tree.is( second, top, "top.txt" );
	tree.move( first, second );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 1u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "outer" );
}

// What changed inside a moved directory tree before it was scanned is reported after its Moved
// event: deleted entries first, each before its parent directory, where the Moved event put
// them; then the entries that arrived, parents first, each moved one from where the moves before
// it put it.
UTEST( FileActionBatch, ChangesInsideAMovedTreeFollowItsMovedEvent ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo inner = file.make( "outer/inner", true );
	efsw::FileInfo leaf = file.make( "outer/inner/leaf.txt" );
	efsw::FileInfo renamedFile = file.make( "outer/inner/x.txt" );
	efsw::FileInfo deletedInside = file.make( "outer/inner/del.txt" );
	efsw::FileInfo a = file.make( "outer/a.txt" );
	efsw::FileInfo c = file.make( "outer/c.txt" );
	efsw::FileInfo gone = file.make( "outer/gone.txt" );
	efsw::FileInfo kept = file.make( "outer/kept.txt" );
	efsw::FileInfo created = file.make( "outer/new.txt" );
	tree.was( inner, "inner" );
	tree.was( leaf, "inner/leaf.txt" );
	tree.was( renamedFile, "inner/x.txt" );
	tree.was( deletedInside, "inner/del.txt" );
	tree.was( a, "a.txt" );
	tree.was( c, "c.txt" );
	tree.was( gone, "gone.txt" );
	tree.was( kept, "kept.txt" );
	tree.is( second, inner, "renamed" );
	tree.is( second, leaf, "renamed/leaf.txt" );
	tree.is( second, renamedFile, "renamed/y.txt" );
	tree.is( second, a, "b.txt" );
	tree.is( second, c, "renamed/c.txt" );
	tree.is( second, kept, "kept.txt" );
	tree.is( second, created, "new.txt" );
	tree.move( first, second );
	runPass( batch, watches );

	struct Expected {
		efsw::Action Action;
		std::string Name;
		std::string Old;
	};
	const std::vector<Expected> expected{
		{ efsw::Actions::Moved, "outer", "" },
		{ efsw::Actions::Delete, "del.txt", "" },
		{ efsw::Actions::Delete, "gone.txt", "" },
		{ efsw::Actions::Moved, "b.txt", slashes( "/dst/outer/a.txt" ) },
		{ efsw::Actions::Add, "new.txt", "" },
		{ efsw::Actions::Moved, "renamed", slashes( "/dst/outer/inner" ) },
		{ efsw::Actions::Moved, "c.txt", slashes( "/dst/outer/c.txt" ) },
		{ efsw::Actions::Moved, "y.txt", slashes( "/dst/outer/renamed/x.txt" ) } };
	auto events = listener.getEvents();
	ASSERT_EQ( expected.size(), events.size() );
	for ( size_t i = 0; i < expected.size(); i++ ) {
		EXPECT_EQ( expected[i].Action, std::get<0>( events[i] ) );
		EXPECT_TRUE( expected[i].Name == std::get<1>( events[i] ) );
		if ( i > 0 )
			EXPECT_TRUE( expected[i].Old == std::get<2>( events[i] ) );
	}
}

/// A watch whose entries arrive after its first scan of the pass: only a rescan reports them.
class LateWatch : public FakeWatch {
  public:
	std::vector<Pending> Late;

	using FakeWatch::FakeWatch;

	void watch() override {
		FakeWatch::watch();
		Next.swap( Late );
	}

	void reportLate( const std::string& directory, const std::string& filename, efsw::Action action,
					 const efsw::FileInfo& info ) {
		report( directory, filename, action, info );
		Late.push_back( Next.back() );
		Next.pop_back();
	}
};

// A directory moved to a watch whose scan renamed files inside it, the halves of a swap seen
// at different moments: the comparison of its trees reports the swap, and the watch's own
// rename, from a name the listener never saw, is not reported too.
UTEST( FileActionBatch, RenameFoundInsideAComparedTreeIsItsComparison ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo a = file.make( "outer/a" );
	efsw::FileInfo b = file.make( "outer/b" );
	tree.was( a, "a" );
	tree.was( b, "b" );
	// Swapped through t: a to t, b to a, t to b.
	tree.is( second, b, "a" );
	tree.is( second, a, "b" );
	tree.move( first, second );
	second.report( "/dst/outer/", "b", efsw::Actions::Moved, a );
	second.Next.back().Old = "t";
	runPass( batch, watches );

	struct Expected {
		efsw::Action Action;
		std::string Name;
		std::string Old;
	};
	const std::vector<Expected> expected{ { efsw::Actions::Moved, "outer", "" },
										  { efsw::Actions::Delete, "b", "" },
										  { efsw::Actions::Moved, "b", slashes( "/dst/outer/a" ) },
										  { efsw::Actions::Add, "a", "" } };
	auto events = listener.getEvents();
	ASSERT_EQ( expected.size(), events.size() );
	for ( size_t i = 0; i < expected.size(); i++ ) {
		EXPECT_EQ( expected[i].Action, std::get<0>( events[i] ) );
		EXPECT_TRUE( expected[i].Name == std::get<1>( events[i] ) );
		// The directory's source is absolute, with a drive on Windows: not compared.
		if ( i > 0 )
			EXPECT_TRUE( expected[i].Old == std::get<2>( events[i] ) );
	}
}

// A directory moved out of a moved one to a watch scanned before the destination, after that
// scan: the tree lost it, so the watches scanned before are scanned again, and find it in the same
// pass. With no Delete of its own to pair with, it is reported as deleted from the tree, then
// added with what it holds, as a directory that left a compared tree.
UTEST( FileActionBatch, EntryMovedOutOfAMovedTreeToAnEarlierWatch ) {
	START_BATCH_TEST();
	LateWatch other( 4, batch, &listener );
	MovedTree tree( file );
	efsw::FileInfo inner = file.make( "outer/inner", true );
	efsw::FileInfo leaf = file.make( "outer/inner/file" );
	efsw::FileInfo kept = file.make( "outer/kept" );
	tree.was( inner, "inner" );
	tree.was( leaf, "inner/file" );
	tree.was( kept, "kept" );
	tree.is( second, kept, "kept" );
	tree.move( first, second );
	other.reportLate( "/other/", "inner", efsw::Actions::Add, inner );
	other.Tree.push_back( at( inner, "/other/inner" ) );
	other.Tree.push_back( at( leaf, "/other/inner/file" ) );
	runPass( batch, { &other, &second, &first } );
	runPass( batch, { &other, &second, &first } );

	// Its scan of each pass, and the rescan.
	EXPECT_EQ( 3, other.Scans );
	struct Expected {
		efsw::Action Action;
		std::string Name;
	};
	const std::vector<Expected> expected{ { efsw::Actions::Moved, "outer" },
										  { efsw::Actions::Delete, "file" },
										  { efsw::Actions::Delete, "inner" },
										  { efsw::Actions::Add, "inner" },
										  { efsw::Actions::Add, "file" } };
	auto events = listener.getEvents();
	ASSERT_EQ( expected.size(), events.size() );
	for ( size_t i = 0; i < expected.size(); i++ ) {
		EXPECT_EQ( expected[i].Action, std::get<0>( events[i] ) );
		EXPECT_TRUE( expected[i].Name == std::get<1>( events[i] ) );
	}
}

// A directory moved to a watch whose earlier Delete holds it to the next pass, where its scan
// finds a file of the directory renamed out of it: the held move is compared with the tree it
// arrived with, and the rename follows it, reported once.
UTEST( FileActionBatch, HeldMoveIsComparedWithTheTreeItArrivedWith ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo leaf = file.make( "outer/f" );
	efsw::FileInfo unrelated = file.make( "unrelated" );
	tree.was( leaf, "f" );
	tree.is( second, leaf, "f" );
	first.report( "/src/outer/", "f", efsw::Actions::Delete, leaf );
	second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	tree.move( first, second );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	// The file renamed out of the directory before the next scan.
	second.Tree.clear();
	second.report( "/dst/", "n5", efsw::Actions::Add, leaf );
	second.report( "/dst/outer/", "f", efsw::Actions::Delete, leaf );
	runPass( batch, watches );

	auto events = listener.getEvents();
	size_t deletes = 0;
	for ( const auto& event : events )
		if ( efsw::Actions::Delete == std::get<0>( event ) && std::get<1>( event ) == "f" )
			deletes++;
	EXPECT_EQ( 1u, deletes );
	ASSERT_EQ( 4u, events.size() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "unrelated" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	// The watch's own events, as it collected them.
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Add, "n5" ) );
	EXPECT_EQ( 3, listener.indexOf( efsw::Actions::Delete, "f" ) );
}

// A directory moved, then a file moved out of it to another watch: the file's Moved event comes
// after the directory's, so it is moved from where that event put it. When the directory's new
// watch does not watch inside it, the file arrives from outside the watched directories: an Add,
// with no Delete, since the directory's move took it away.
UTEST( FileActionBatch, MoveOutOfAMovedDirectoryIsFromItsNewPath ) {
	for ( bool watchesTrees : { true, false } ) {
		START_BATCH_TEST();
		efsw::FileInfo directory = file.make( "d", true );
		efsw::FileInfo inside = file.make( "d/f" );
		second.WatchesTrees = watchesTrees;
		first.report( "/a/", "d", efsw::Actions::Delete, directory );
		first.report( "/a/d/", "f", efsw::Actions::Delete, inside );
		second.report( "/", "d", efsw::Actions::Add, directory );
		third.report( "/c/", "n7", efsw::Actions::Add, inside );
		runPass( batch, watches );

		auto events = listener.getEvents();
		ASSERT_EQ( 2u, events.size() );
		EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
		EXPECT_TRUE( std::get<1>( events[0] ) == "d" );
		EXPECT_TRUE( std::get<1>( events[1] ) == "n7" );
		if ( watchesTrees ) {
			EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[1] ) );
			EXPECT_TRUE( std::get<2>( events[1] ) == slashes( "/d/f" ) );
		} else {
			EXPECT_EQ( efsw::Actions::Add, std::get<0>( events[1] ) );
		}
	}
}

// The same, with the file renamed inside the directory: its watch's rename follows the held
// move, from the name the move arrived with, which the comparison does not report again.
UTEST( FileActionBatch, HeldMoveIsFollowedByARenameInsideIt ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo leaf = file.make( "outer/f" );
	efsw::FileInfo unrelated = file.make( "unrelated" );
	tree.was( leaf, "f" );
	tree.is( second, leaf, "f" );
	first.report( "/src/outer/", "f", efsw::Actions::Delete, leaf );
	second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	tree.move( first, second );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	second.Tree.clear();
	tree.is( second, leaf, "g" );
	second.report( "/dst/outer/", "g", efsw::Actions::Moved, leaf );
	second.Next.back().Old = "f";
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 3u, events.size() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "unrelated" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Moved, "g" ) );
	EXPECT_TRUE( std::get<2>( events[2] ) == "f" );
}

// The same, with a file added inside the directory: its watch's Add follows the held move.
UTEST( FileActionBatch, HeldMoveIsFollowedByAnAddInsideIt ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo leaf = file.make( "outer/f" );
	efsw::FileInfo added = file.make( "outer/new" );
	efsw::FileInfo unrelated = file.make( "unrelated" );
	tree.was( leaf, "f" );
	tree.is( second, leaf, "f" );
	second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	tree.move( first, second );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	tree.is( second, added, "new" );
	second.report( "/dst/outer/", "new", efsw::Actions::Add, added );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 3u, events.size() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "unrelated" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Add, "new" ) );
}

// Seed 146: an arrival waits behind a Delete, and its whole directory is renamed before
// release. The comparison must still find its tree and rewind the later changes there.
UTEST( FileActionBatch, HeldArrivalComparedBeforeItsDirectoryIsRenamed ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	const efsw::FileInfo leaf = file.make( "outer/f" );
	const efsw::FileInfo added = file.make( "outer/new" );
	const efsw::FileInfo gone = file.make( "outer/gone" );
	const efsw::FileInfo unrelated = file.make( "unrelated" );
	tree.was( leaf, "f" );
	tree.was( gone, "gone" );
	tree.is( second, added, "new" );
	tree.is( second, gone, "gone" );
	second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	tree.move( first, second );
	third.report( "/other/", "f", efsw::Actions::Add, leaf );
	runPass( batch, watches );
	ASSERT_EQ( 1u, listener.getEventCount() );
	ASSERT_EQ( 0, listener.indexOf( efsw::Actions::Add, "f" ) );

	second.Tree = { at( added, "/dst/renamed/new" ), at( leaf, "/dst/renamed/returned" ) };
	second.MissingTrees.insert( slashes( "/dst/outer" ) );
	second.report( "/dst/", "renamed", efsw::Actions::Moved, tree.Outer );
	second.Next.back().Old = "outer";
	second.report( "/dst/renamed/", "returned", efsw::Actions::Add, leaf );
	second.report( "/dst/renamed/", "gone", efsw::Actions::Delete, gone );
	third.report( "/other/", "f", efsw::Actions::Delete, leaf );
	runPass( batch, watches );
	runPass( batch, watches );
	EXPECT_EQ( 8u, listener.getEventCount() );
	size_t goneDeletes = 0;
	for ( const auto& event : listener.getEvents() )
		goneDeletes +=
			std::get<0>( event ) == efsw::Actions::Delete && std::get<1>( event ) == "gone";
	EXPECT_EQ( 1u, goneDeletes );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Delete, "f" ) );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "new" ) );
	EXPECT_LT( listener.indexOf( efsw::Actions::Moved, "outer" ),
			   listener.indexOf( efsw::Actions::Delete, "f" ) );
	EXPECT_LT( listener.indexOf( efsw::Actions::Add, "new" ),
			   listener.indexOf( efsw::Actions::Moved, "renamed" ) );
	EXPECT_LT( listener.indexOf( efsw::Actions::Moved, "renamed" ),
			   listener.indexOf( efsw::Actions::Moved, "returned" ) );
}

// The arrival and its later rename can both be held in one pass. On release the snapshot is
// already at the rename's path, even though no new rename was collected during that pass.
UTEST( FileActionBatch, HeldArrivalFollowsARenameHeldWithIt ) {
	for ( bool laterChange : { false, true } ) {
		START_BATCH_TEST();
		MovedTree tree( file );
		const auto leaf = file.make( "outer/f" );
		const auto added = file.make( "outer/new" );
		const auto unrelated = file.make( "unrelated" );
		const auto later = file.make( "later" );
		second.LinkedTree = { at( later, "/x" ), at( later, "/dst/renamed-x/outside" ) };
		tree.was( leaf, "f" );
		second.Tree = { at( added, "/dst/renamed/new" ) };
		second.MissingTrees.insert( slashes( "/dst/outer" ) );
		second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
		tree.move( first, second );
		second.report( "/dst/", "renamed", efsw::Actions::Moved, tree.Outer );
		second.Next.back().Old = "outer";
		if ( laterChange ) {
			second.Tree.push_back( at( later, "/dst/renamed/later" ) );
			second.report( "/dst/renamed/", "later", efsw::Actions::Add, later );
		}
		runPass( batch, watches );
		EXPECT_EQ( 0u, listener.getEventCount() );
		runPass( batch, watches );
		ASSERT_EQ( laterChange ? 6u : 5u, listener.getEventCount() );
		EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "unrelated" ) );
		EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "outer" ) );
		EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Delete, "f" ) );
		EXPECT_EQ( 3, listener.indexOf( efsw::Actions::Add, "new" ) );
		EXPECT_EQ( 4, listener.indexOf( efsw::Actions::Moved, "renamed" ) );
		if ( laterChange )
			EXPECT_EQ( 5, listener.indexOf( efsw::Actions::Add, "later" ) );
	}
}

// Native scans can report an Add/Delete at the old path and an Add after relocating their
// watch. If held together, the comparison covers both old-path records, not just the Add.
UTEST( FileActionBatch, HeldArrivalKeepsChangesCollectedBeforeItsRename ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	const auto leaf = file.make( "outer/f" );
	const auto unrelated = file.make( "unrelated" );
	tree.was( leaf, "f" );
	second.Tree = { at( leaf, "/dst/renamed/returned" ) };
	second.MissingTrees.insert( slashes( "/dst/outer" ) );
	second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	tree.move( first, second );
	second.report( "/dst/outer/", "returned", efsw::Actions::Add, leaf );
	second.report( "/dst/outer/", "returned", efsw::Actions::Delete, leaf );
	second.report( "/dst/", "renamed", efsw::Actions::Moved, tree.Outer );
	second.Next.back().Old = "outer";
	second.report( "/dst/renamed/", "returned", efsw::Actions::Add, leaf );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );
	runPass( batch, watches );
	ASSERT_EQ( 5u, listener.getEventCount() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "unrelated" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Delete, "f" ) );
	EXPECT_EQ( 3, listener.indexOf( efsw::Actions::Moved, "renamed" ) );
	EXPECT_EQ( 4, listener.indexOf( efsw::Actions::Add, "returned" ) );
}

// A file leaving an arriving tree cannot name that arrival's path before the held parent
// move is delivered. Its destination follows the parent's hold even in another registration.
UTEST( FileActionBatch, MoveOutOfAnArrivalWaitsForItsHeldParent ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	const auto leaf = file.make( "outer/f" );
	const auto unrelated = file.make( "unrelated" );
	tree.was( leaf, "f" );
	second.MissingTrees.insert( slashes( "/dst/outer" ) );
	second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	tree.move( first, second );
	second.report( "/dst/outer/", "f", efsw::Actions::Delete, leaf );
	second.report( "/dst/", "renamed", efsw::Actions::Moved, tree.Outer );
	second.Next.back().Old = "outer";
	third.report( "/other/", "f", efsw::Actions::Add, leaf );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );
	runPass( batch, watches );
	runPass( batch, watches );
	const auto events = listener.getEvents();
	ASSERT_EQ( 5u, events.size() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "unrelated" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Delete, "f" ) );
	// The unrelated destination's Add and the later root rename may take either order.
	EXPECT_GT( listener.indexOf( efsw::Actions::Add, "f" ), 2 );
	EXPECT_GT( listener.indexOf( efsw::Actions::Moved, "renamed" ), 2 );
}

// A Delete inside a directory, held to the next pass, where the directory moves to another
// watch: it happened before the move, and is delivered before it, at the path it had.
UTEST( FileActionBatch, HeldDeleteInsideADirectoryMovedLater ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "d", true );
	efsw::FileInfo gone = file.make( "d/gone" );
	efsw::FileInfo unrelated = file.make( "unrelated" );
	second.report( "/s/", "unrelated", efsw::Actions::Delete, unrelated );
	second.report( "/s/d/", "gone", efsw::Actions::Delete, gone );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	second.report( "/s/", "d", efsw::Actions::Delete, directory );
	third.report( "/t/", "d", efsw::Actions::Add, directory );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 3u, events.size() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "unrelated" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Delete, "gone" ) );
	EXPECT_TRUE( std::get<0>( events[1] ) == efsw::Actions::Delete );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Moved, "d" ) );
}

// Two held moves compared in one pass, each with renames inside it since it arrived, the first
// with an entry renamed before the move too: the renamed entries of both comparisons stay valid
// until the pass is delivered.
UTEST( FileActionBatch, TwoHeldMovesWithRenamesInOnePass ) {
	START_BATCH_TEST();
	efsw::FileInfo o1 = file.make( "o1", true );
	efsw::FileInfo o2 = file.make( "o2", true );
	efsw::FileInfo a = file.make( "o1/a" );
	efsw::FileInfo b = file.make( "o2/b" );
	efsw::FileInfo c = file.make( "o2/c" );
	efsw::FileInfo unrelated = file.make( "unrelated" );
	std::vector<efsw::FileInfoList> before1( 1 ), before2( 1 );
	before1[0].push_back( at( a, "/src/o1/e" ) );
	before2[0].push_back( at( b, "/src/o2/e2" ) );
	before2[0].push_back( at( c, "/src/o2/h2" ) );
	second.Tree = { at( a, "/dst/o1/f" ), at( b, "/dst/o2/f2" ), at( c, "/dst/o2/i2" ) };
	// Held by the Delete before the moves in their destination's watch.
	second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	first.report( "/src/", "o1", efsw::Actions::Delete, o1 );
	first.GiveUp.emplace_back( at( o1, "/src/o1" ), std::move( before1 ) );
	first.report( "/src/", "o2", efsw::Actions::Delete, o2 );
	first.GiveUp.emplace_back( at( o2, "/src/o2" ), std::move( before2 ) );
	second.report( "/dst/", "o1", efsw::Actions::Add, o1 );
	second.report( "/dst/", "o2", efsw::Actions::Add, o2 );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	second.Tree = { at( a, "/dst/o1/g" ), at( b, "/dst/o2/g2" ), at( c, "/dst/o2/j2" ) };
	second.report( "/dst/o1/", "g", efsw::Actions::Moved, a );
	second.Next.back().Old = "f";
	second.report( "/dst/o2/", "g2", efsw::Actions::Moved, b );
	second.Next.back().Old = "f2";
	second.report( "/dst/o2/", "j2", efsw::Actions::Moved, c );
	second.Next.back().Old = "i2";
	runPass( batch, watches );

	// Each move with its renames before the hold, from the tree it left, then the renames since,
	// as the watch found them.
	struct Expected {
		std::string Name;
		std::string Old;
	};
	const std::vector<Expected> expected{ { "unrelated", "" },
										  { "o1", "" },
										  { "f", slashes( "/dst/o1/e" ) },
										  { "o2", "" },
										  { "f2", slashes( "/dst/o2/e2" ) },
										  { "i2", slashes( "/dst/o2/h2" ) },
										  { "g", "f" },
										  { "g2", "f2" },
										  { "j2", "i2" } };
	auto events = listener.getEvents();
	ASSERT_EQ( expected.size(), events.size() );
	EXPECT_EQ( efsw::Actions::Delete, std::get<0>( events[0] ) );
	for ( size_t i = 1; i < expected.size(); i++ ) {
		EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[i] ) );
		EXPECT_TRUE( expected[i].Name == std::get<1>( events[i] ) );
		// The directories' sources are absolute, with a drive on Windows: not compared.
		if ( !expected[i].Old.empty() )
			EXPECT_TRUE( expected[i].Old == std::get<2>( events[i] ) );
	}
}

// A directory renamed within its directory while its contents changed, as when it left for
// another watch and came back under another name in one pass: its snapshot reports a Delete and
// an Add, which are the directory's move, by its name as a watch reports a rename. What moved
// with it keeps its path relative to it.
UTEST( FileActionBatch, DirectoryRenamedWhileItsContentsChanged ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "p", true );
	efsw::FileInfo inner = file.make( "p/x", true );
	efsw::FileInfo kept = file.make( "p/y" );
	first.report( "/a/", "r", efsw::Actions::Add, directory );
	first.report( "/a/r/", "x", efsw::Actions::Add, inner );
	first.report( "/a/", "p", efsw::Actions::Delete, directory );
	first.report( "/a/p/", "y", efsw::Actions::Delete, kept );
	first.report( "/a/p/", "x", efsw::Actions::Delete, inner );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 1u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "r" );
	EXPECT_TRUE( std::get<2>( events[0] ) == "p" );
}

// A directory added, then deleted with its parent, with both events in one pass: not a rename.
UTEST( FileActionBatch, AddAndDeleteAtOnePathAreNotARename ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "x", true );
	first.report( "/a/", "x", efsw::Actions::Add, directory );
	first.report( "/a/", "x", efsw::Actions::Delete, directory );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 2u, events.size() );
	EXPECT_EQ( efsw::Actions::Add, std::get<0>( events[0] ) );
	EXPECT_EQ( efsw::Actions::Delete, std::get<0>( events[1] ) );
}

// A directory moved out of one deleted in the same pass, to a watch whose earlier Delete holds
// it to the next pass: the deleted directory is held with it, so that the move does not name a
// source the listener was told is gone, and the directory's Delete still waits for it.
UTEST( FileActionBatch, DeletedDirectoryWaitsForAHeldMoveOutOfIt ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "d", true );
	efsw::FileInfo moved = file.make( "d/n5", true );
	efsw::FileInfo unrelated = file.make( "unrelated" );
	first.report( "/a/", "d", efsw::Actions::Delete, directory );
	first.report( "/a/d/", "n5", efsw::Actions::Delete, moved );
	third.report( "/c/", "unrelated", efsw::Actions::Delete, unrelated );
	third.report( "/c/", "n5", efsw::Actions::Add, moved );
	runPass( batch, watches );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "d" ) );

	runPass( batch, watches );
	const int move = listener.indexOf( efsw::Actions::Moved, "n5" );
	const int deleted = listener.indexOf( efsw::Actions::Delete, "d" );
	EXPECT_LE( 0, move );
	EXPECT_LT( move, deleted );
	EXPECT_EQ( 3u, listener.getEventCount() );
}

// A directory moved, and a file moved out of it to a watch whose earlier Delete holds the file's
// move to the next pass: the directory's move waits with it. Delivered in one pass, the file's
// move follows the directory's Moved event, which reports it deleted from the tree, so it is
// added where it went, instead of a move from a source the listener was told is gone.
UTEST( FileActionBatch, MovedDirectoryWaitsForAHeldMoveOutOfIt ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo leaving = file.make( "outer/x" );
	efsw::FileInfo unrelated = file.make( "unrelated" );
	tree.was( leaving, "x" );
	first.report( "/src/outer/", "x", efsw::Actions::Delete, leaving );
	tree.move( first, second );
	third.report( "/other/", "unrelated", efsw::Actions::Delete, unrelated );
	third.report( "/other/", "x", efsw::Actions::Add, leaving );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	runPass( batch, watches );
	auto events = listener.getEvents();
	ASSERT_EQ( 4u, events.size() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Delete, "x" ) );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Delete, "unrelated" ) );
	EXPECT_EQ( 3, listener.indexOf( efsw::Actions::Add, "x" ) );
}

// A directory moved to a watch scanned first, out of a directory its own watch found renamed:
// the move comes before that rename, so its source is named as the listener knows it, under the
// directory's old name.
UTEST( FileActionBatch, MoveBeforeTheRenameOfItsSourceDirectory ) {
	START_BATCH_TEST();
	efsw::FileInfo renamedDirectory = file.make( "n113", true );
	efsw::FileInfo moved = file.make( "n96", true );
	first.report( "/c/", "n96", efsw::Actions::Add, moved );
	second.report( "/b/", "n128", efsw::Actions::Moved, renamedDirectory );
	second.Next.back().Old = "n113";
	second.report( "/b/n128/n83/", "n96", efsw::Actions::Delete, moved );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 2u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "n96" );
	const std::string known = slashes( "/b/n113/n83/n96" );
	const std::string& old = std::get<2>( events[0] );
	// Absolute, with a drive on Windows.
	EXPECT_TRUE( old.size() >= known.size() &&
				 0 == old.compare( old.size() - known.size(), known.size(), known ) );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[1] ) );
	EXPECT_TRUE( std::get<1>( events[1] ) == "n128" );
}

// Two renames hold the source: a directory inside another, then the outer one. Both are undone,
// the latest first.
UTEST( FileActionBatch, MoveBeforeTwoRenamesOfItsSourceDirectories ) {
	START_BATCH_TEST();
	efsw::FileInfo inner = file.make( "inner", true );
	efsw::FileInfo outer = file.make( "outer", true );
	efsw::FileInfo moved = file.make( "x" );
	// In the platform's separators, as the backends report directories: the old paths are
	// built from them.
	first.report( slashes( "/c/" ), "x", efsw::Actions::Add, moved );
	second.report( slashes( "/w/b/" ), "d", efsw::Actions::Moved, inner );
	second.Next.back().Old = "c";
	second.report( slashes( "/w/" ), "e", efsw::Actions::Moved, outer );
	second.Next.back().Old = "b";
	second.report( slashes( "/w/e/d/" ), "x", efsw::Actions::Delete, moved );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 3u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	const std::string known = slashes( "/w/b/c/x" );
	const std::string& old = std::get<2>( events[0] );
	EXPECT_TRUE( old.size() >= known.size() &&
				 0 == old.compare( old.size() - known.size(), known.size(), known ) );
}

// As above, with the rename and the Delete reported under different IDs of one registration,
// as kqueue reports each directory with its own.
UTEST( FileActionBatch, MoveBeforeTheRenameOfItsSourceDirectoryInOneRegistration ) {
	START_BATCH_TEST();
	efsw::FileInfo renamedDirectory = file.make( "n113", true );
	efsw::FileInfo moved = file.make( "n96", true );
	first.report( "/c/", "n96", efsw::Actions::Add, moved );
	second.report( "/b/", "n128", efsw::Actions::Moved, renamedDirectory );
	second.Next.back().Old = "n113";
	second.report( "/b/n128/n83/", "n96", efsw::Actions::Delete, moved );
	second.Next.back().Id = 7;
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 2u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "n96" );
	const std::string known = slashes( "/b/n113/n83/n96" );
	const std::string& old = std::get<2>( events[0] );
	EXPECT_TRUE( old.size() >= known.size() &&
				 0 == old.compare( old.size() - known.size(), known.size(), known ) );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[1] ) );
}

// The rename of the source's directory is held to the next pass with the events of its
// registration after a held one: the move, delivered now, names its source as the listener
// still knows it.
UTEST( FileActionBatch, MoveBeforeAHeldRenameOfItsSourceDirectory ) {
	START_BATCH_TEST();
	efsw::FileInfo gone = file.make( "gone" );
	efsw::FileInfo renamedDirectory = file.make( "old", true );
	efsw::FileInfo moved = file.make( "child", true );
	first.report( "/c/", "child", efsw::Actions::Add, moved );
	second.report( "/b/", "gone", efsw::Actions::Delete, gone );
	second.report( "/b/", "new", efsw::Actions::Moved, renamedDirectory );
	second.Next.back().Old = "old";
	second.report( "/b/new/sub/", "child", efsw::Actions::Delete, moved );
	runPass( batch, watches );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 3u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "child" );
	const std::string known = slashes( "/b/old/sub/child" );
	const std::string& old = std::get<2>( events[0] );
	EXPECT_TRUE( old.size() >= known.size() &&
				 0 == old.compare( old.size() - known.size(), known.size(), known ) );
	EXPECT_TRUE( std::get<1>( events[2] ) == "new" );
}

// A listener removes the source's registration before its directory rename is delivered: the
// listener never learns the new name, so the move delivered after it names its source as before.
UTEST( FileActionBatch, MoveAfterACanceledRenameOfItsSourceDirectory ) {
	START_BATCH_TEST();
	(void)watches;
	RemovingListener removerListener;
	FakeWatch remover( 4, batch, &removerListener );
	removerListener.Batch = &batch;
	removerListener.Removed = &second;
	efsw::FileInfo renamedDirectory = file.make( "n113", true );
	efsw::FileInfo moved = file.make( "n96", true );
	remover.report( "/other/", "other.txt", efsw::Actions::Modified, efsw::FileInfo() );
	second.report( "/b/", "n128", efsw::Actions::Moved, renamedDirectory );
	second.Next.back().Old = "n113";
	second.report( "/b/n128/n83/", "n96", efsw::Actions::Delete, moved );
	first.report( "/c/", "n96", efsw::Actions::Add, moved );
	runPass( batch, { &remover, &second, &first } );

	auto events = listener.getEvents();
	ASSERT_EQ( 1u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "n96" );
	const std::string known = slashes( "/b/n113/n83/n96" );
	const std::string& old = std::get<2>( events[0] );
	EXPECT_TRUE( old.size() >= known.size() &&
				 0 == old.compare( old.size() - known.size(), known.size(), known ) );
}

// The source's evidence of a tree may be split: a generic watch that found its directory gone
// emptied its snapshot and reported a Delete for each entry, while others gave up their
// snapshots. Both count, once each.
// A file passed through an earlier registration, then entered an arriving tree before its
// initial snapshot. Its earlier move does not report the path found inside that tree.
UTEST( FileActionBatch, EarlierMoveDoesNotHideALaterArrivalInATree ) {
	START_BATCH_TEST();
	FakeWatch fourth( 4, batch, &listener );
	watches.push_back( &fourth );
	const auto directory = file.make( "tree", true );
	const auto unchanged = file.make( "unchanged" );
	first.report( "/first/", "g", efsw::Actions::Delete, file.Info );
	second.report( "/second/", "g", efsw::Actions::Add, file.Info );
	third.report( "/third/", "tree", efsw::Actions::Add, directory );
	third.Tree = { at( unchanged, "/third/tree/unchanged" ),
				   at( file.Info, "/third/tree/arrived" ) };
	fourth.report( "/fourth/", "tree", efsw::Actions::Delete, directory );
	fourth.GiveUp.push_back(
		{ at( directory, "/fourth/tree" ), { { at( unchanged, "/fourth/tree/unchanged" ) } } } );
	runPass( batch, watches );
	const auto events = listener.getEvents();
	ASSERT_EQ( 3u, events.size() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "g" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "tree" ) );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Add, "arrived" ) );

	// The intermediate watch observes the departure on its next scan. Its ordinary Delete
	// must still be reported, rather than being consumed by the arrival comparison.
	second.report( "/second/", "g", efsw::Actions::Delete, file.Info );
	runPass( batch, watches );
	runPass( batch, watches );
	EXPECT_EQ( 3, listener.indexOf( efsw::Actions::Delete, "g" ) );
	EXPECT_EQ( 4u, listener.getEventCount() );
}

UTEST( FileActionBatch, TreeEvidenceFromSnapshotsAndDeletes ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo inner = file.make( "outer/inner", true );
	efsw::FileInfo leaf = file.make( "outer/inner/leaf.txt" );
	efsw::FileInfo top = file.make( "outer/top.txt" );
	tree.was( inner, "inner" );
	tree.was( top, "top.txt" );
	tree.is( second, inner, "renamed" );
	tree.is( second, leaf, "renamed/leaf.txt" );
	tree.is( second, top, "top.txt" );
	// Reported as Deletes, and also in the snapshot given up.
	first.report( "/src/outer/inner/", "leaf.txt", efsw::Actions::Delete, leaf );
	first.report( "/src/outer/", "top.txt", efsw::Actions::Delete, top );
	tree.move( first, second );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 2u, events.size() );
	EXPECT_TRUE( std::get<1>( events[0] ) == "outer" );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[1] ) );
	EXPECT_TRUE( std::get<1>( events[1] ) == "renamed" );
}

// A directory moved out of one that was then deleted, to a watch scanned before: the deleted
// directory's Delete is held to the next pass, and its tree is still the evidence of the moved
// one, so what was created inside the moved directory follows its Moved event.
UTEST( FileActionBatch, TreeEvidenceOfAHeldDelete ) {
	START_BATCH_TEST();
	efsw::FileInfo parent = file.make( "p", true );
	efsw::FileInfo moved = file.make( "p/m", true );
	efsw::FileInfo created = file.make( "p/m/new.txt" );
	std::vector<efsw::FileInfoList> before( 1 );
	before[0].push_back( at( moved, "/src/p/m" ) );
	third.report( "/src/", "p", efsw::Actions::Delete, parent );
	third.report( "/src/p/", "m", efsw::Actions::Delete, moved );
	third.GiveUp.emplace_back( at( parent, "/src/p" ), std::move( before ) );
	first.report( "/dst/", "m", efsw::Actions::Add, moved );
	first.Tree.push_back( at( created, "/dst/m/new.txt" ) );

	runPass( batch, watches );
	auto events = listener.getEvents();
	ASSERT_EQ( 2u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "m" );
	EXPECT_EQ( efsw::Actions::Add, std::get<0>( events[1] ) );
	EXPECT_TRUE( std::get<1>( events[1] ) == "new.txt" );

	runPass( batch, watches );
	EXPECT_EQ( 3u, listener.getEventCount() );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Delete, "p" ) );
}

// Hard links share an identity: the links whose paths match are kept, and a single remaining
// one on each end is a move.
UTEST( FileActionBatch, HardLinksInsideAMovedTree ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo linked = file.make( "outer/linked.txt" );
	tree.was( linked, "a.txt" );
	tree.was( linked, "h.txt" );
	tree.is( second, linked, "a.txt" );
	tree.is( second, linked, "h2.txt" );
	tree.move( first, second );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 2u, events.size() );
	EXPECT_TRUE( std::get<1>( events[0] ) == "outer" );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[1] ) );
	EXPECT_TRUE( std::get<1>( events[1] ) == "h2.txt" );
	EXPECT_TRUE( std::get<2>( events[1] ) == slashes( "/dst/outer/h.txt" ) );
}

// The evidence is only used to compare the trees of a matched move: a directory that left the
// watches, a destination that does not watch inside the directory, or a later pass, never report
// it on its own.
UTEST( FileActionBatch, EvidenceIsNeverReportedOnItsOwn ) {
	START_BATCH_TEST();
	efsw::FileInfo leaf = file.make( "leaf.txt" );
	{
		// Left every watch.
		MovedTree tree( file );
		tree.was( leaf, "leaf.txt" );
		first.report( "/src/", "outer", efsw::Actions::Delete, tree.Outer );
		first.GiveUp.emplace_back( at( tree.Outer, "/src/outer" ), std::move( tree.Before ) );
		runPass( batch, watches );
		auto events = listener.getEvents();
		ASSERT_EQ( 1u, events.size() );
		EXPECT_EQ( efsw::Actions::Delete, std::get<0>( events[0] ) );
		// It arrives a pass later: the evidence is gone.
		listener.clearEvents();
		tree.is( second, leaf, "renamed.txt" );
		second.report( "/dst/", "outer", efsw::Actions::Add, tree.Outer );
		runPass( batch, watches );
		events = listener.getEvents();
		ASSERT_EQ( 1u, events.size() );
		EXPECT_EQ( efsw::Actions::Add, std::get<0>( events[0] ) );
		second.Tree.clear();
	}
	{
		// The destination does not watch inside it.
		listener.clearEvents();
		MovedTree tree( file );
		tree.was( leaf, "leaf.txt" );
		tree.is( second, leaf, "renamed.txt" );
		second.WatchesTrees = false;
		tree.move( first, second );
		runPass( batch, watches );
		auto events = listener.getEvents();
		ASSERT_EQ( 1u, events.size() );
		EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
		second.WatchesTrees = true;
		second.Tree.clear();
	}
}

namespace {

/// A tree whose file was renamed after the move, delivered to a destination listener that
/// removes a registration on the Moved event of the directory.
/// @param destination Whether it removes its own registration, or the source's.
void runRemovalDuringTree( bool destination, MovedFile& file, int* utest_result ) {
	efsw::FileActionBatch batch;
	TestListener sourceListener;
	RemovingListener destinationListener;
	FakeWatch source( 1, batch, &sourceListener );
	FakeWatch target( 2, batch, &destinationListener );
	destinationListener.Batch = &batch;
	destinationListener.Removed = destination ? static_cast<efsw::Watcher*>( &target ) : &source;
	MovedTree tree( file );
	efsw::FileInfo leaf = file.make( "outer/leaf" + std::to_string( destination ) + ".txt" );
	tree.was( leaf, "leaf.txt" );
	tree.is( target, leaf, "renamed.txt" );
	tree.move( source, target );
	runPass( batch, { &source, &target } );

	auto events = destinationListener.getEvents();
	ASSERT_EQ( destination ? 1u : 2u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "outer" );
	if ( !destination )
		EXPECT_TRUE( std::get<1>( events[1] ) == "renamed.txt" );
	EXPECT_EQ( 0u, sourceListener.getEventCount() );
}

} // namespace

// A listener removes the destination's registration on the directory's Moved event: nothing more
// is delivered to it. Removing the source's instead changes nothing for the destination.
UTEST( FileActionBatch, RemovalDuringATreeStopsItsFollowers ) {
	START_BATCH_TEST();
	(void)watches;
	runRemovalDuringTree( true, file, utest_result );
	runRemovalDuringTree( false, file, utest_result );
}

namespace {

/// Records the full path of every event, to replay them.
class PathListener : public efsw::FileWatchListener {
  public:
	struct Recorded {
		efsw::Action Action;
		std::string Path;
		std::string OldPath;
	};
	std::vector<Recorded> Events;

	void handleFileAction( efsw::WatchID, const std::string& dir, const std::string& filename,
						   efsw::Action action, const std::string& oldFilename ) override {
		Events.push_back( { action, dir + filename, oldFilename } );
	}
};

const efsw::FileIdentity Unknown( 0, 0 );

/// A tree of paths, to which the delivered events are applied as a listener would apply them:
/// each must name an entry that exists, or a free name in a directory that exists.
class ReplayTree {
  public:
	std::map<std::string, efsw::FileIdentity> Entries;
	/// The paths deleted so far.
	std::vector<std::string> Deleted;

	/// @return An empty string, or what was wrong with the event.
	std::string apply( PathListener::Recorded event ) {
		// Moved events give their sources canonically, with a drive on Windows; the fake paths
		// have none.
		event.Path = withoutDrive( event.Path );
		event.OldPath = withoutDrive( event.OldPath );
		switch ( event.Action ) {
			case efsw::Actions::Delete:
				if ( !Entries.count( event.Path ) ) {
					// The generic backend reports the entries of a deleted directory after it.
					for ( const std::string& deleted : Deleted )
						if ( 0 == event.Path.compare( 0, deleted.size() + 1, deleted + slash() ) )
							return "";
					return "deletes a missing " + event.Path;
				}
				erase( event.Path );
				Deleted.push_back( event.Path );
				return "";
			case efsw::Actions::Add:
				if ( Entries.count( event.Path ) )
					return "adds an existing " + event.Path;
				if ( !Entries.count( parent( event.Path ) ) )
					return "adds into a missing parent: " + event.Path;
				Entries[event.Path] = Unknown;
				return "";
			case efsw::Actions::Moved: {
				if ( !Entries.count( event.OldPath ) )
					return "moves a missing " + event.OldPath;
				if ( Entries.count( event.Path ) )
					return "moves onto an existing " + event.Path;
				if ( !Entries.count( parent( event.Path ) ) )
					return "moves into a missing parent: " + event.Path;
				if ( 0 ==
					 event.Path.compare( 0, event.OldPath.size() + 1, event.OldPath + slash() ) )
					return "moves into itself: " + event.Path;
				std::map<std::string, efsw::FileIdentity> moved;
				moved[event.Path] = Entries[event.OldPath];
				const std::string below = event.OldPath + slash();
				for ( auto it = Entries.lower_bound( below );
					  it != Entries.end() && 0 == it->first.compare( 0, below.size(), below );
					  ++it )
					moved[event.Path + it->first.substr( event.OldPath.size() )] = it->second;
				erase( event.OldPath );
				Entries.insert( moved.begin(), moved.end() );
				return "";
			}
			default:
				return "";
		}
	}

	static std::string slash() { return std::string( 1, efsw::FileSystem::getOSSlash() ); }

	static std::string withoutDrive( const std::string& path ) {
		return path.size() >= 2 && path[1] == ':' ? path.substr( 2 ) : path;
	}

  private:
	static std::string parent( const std::string& path ) {
		return path.substr( 0, path.rfind( efsw::FileSystem::getOSSlash() ) );
	}

	void erase( const std::string& path ) {
		Entries.erase( path );
		const std::string below = path + slash();
		auto it = Entries.lower_bound( below );
		while ( it != Entries.end() && 0 == it->first.compare( 0, below.size(), below ) )
			it = Entries.erase( it );
	}
};

/// A tree below a moved directory: paths below it, starting with a separator, by identity.
typedef std::map<std::string, std::pair<efsw::FileIdentity, bool>> PlainTree;

efsw::FileInfo synthetic( const std::string& path, const efsw::FileIdentity& identity,
						  bool directory ) {
	efsw::FileInfo info;
	info.Filepath = path;
	info.Device = identity.first;
	info.Inode = identity.second;
	info.Size = 1;
	info.ModificationTime = 1;
	info.LinkCount = 1;
	info.Permissions = directory ? 040755 : 0100644;
	return info;
}

/// Reports an event at a full path from the watch.
void reportAt( FakeWatch& watch, const std::string& path, efsw::Action action,
			   const std::pair<efsw::FileIdentity, bool>& entry ) {
	const size_t slash = path.rfind( efsw::FileSystem::getOSSlash() );
	watch.report( path.substr( 0, slash + 1 ), path.substr( slash + 1 ), action,
				  synthetic( path, entry.first, entry.second ) );
}

/// The identity the replay keeps for an entry: with its kind, so that an entry replaced by one of
/// another kind that reuses its identity, a directory where a file was, is another entry.
efsw::FileIdentity replayed( const std::pair<efsw::FileIdentity, bool>& entry ) {
	return entry.second
			   ? efsw::FileIdentity( entry.first.first | ( 1ull << 62 ), entry.first.second )
			   : entry.first;
}

bool hasIdentity( const PlainTree& tree, const efsw::FileIdentity& identity ) {
	for ( const auto& entry : tree )
		if ( entry.second.first == identity )
			return true;
	return false;
}

/// How the fake watches report entries moving between the tree and other.
enum class Reporting {
	/// As generic watches: the source reports a Delete for each entry that left, and other an
	/// Add for each entry that arrived.
	Entries,
	/// As kqueue watches: the source reports none of the entries of a tree that left, and
	/// other reports the entries that arrived in its directories, and the directories inside a
	/// directory that arrived, not its files.
	Directories
};

/// Moves outer, with the tree before, from the first watch to the second, which finds the tree
/// after; replays the events delivered, and checks that they turn one tree into the other.
/// Entries may move between the tree and a third watch, other, which has its own trees.
/// @param order The order in which the watches are scanned: 0 for the source, 1 for the
/// destination, 2 for other.
void checkReplayInOrder( const PlainTree& before, const PlainTree& after, int* utest_result,
						 const std::string& scenario, const PlainTree& otherBefore,
						 const PlainTree& otherAfter, Reporting reporting,
						 const std::array<int, 3>& order ) {
	const std::string slash = ReplayTree::slash();
	const std::string source = slash + "src" + slash + "outer";
	const std::string destination = slash + "dst" + slash + "outer";
	const std::string other = slash + "other";
	const efsw::FileIdentity outer( 1, 1 );
	efsw::FileActionBatch batch;
	PathListener listener;
	FakeWatch first( 1, batch, &listener );
	FakeWatch second( 2, batch, &listener );
	FakeWatch third( 3, batch, &listener );
	std::vector<efsw::FileInfoList> lists( 1 );
	ReplayTree replay;
	replay.Entries[slash + "src"] = Unknown;
	replay.Entries[slash + "dst"] = Unknown;
	replay.Entries[other] = Unknown;
	replay.Entries[source] = outer;
	for ( const auto& entry : before ) {
		lists[0].push_back(
			synthetic( source + entry.first, entry.second.first, entry.second.second ) );
		replay.Entries[source + entry.first] = replayed( entry.second );
		if ( Reporting::Entries == reporting && hasIdentity( otherAfter, entry.second.first ) &&
			 !hasIdentity( otherBefore, entry.second.first ) )
			reportAt( first, source + entry.first, efsw::Actions::Delete, entry.second );
	}
	for ( const auto& entry : after ) {
		second.Tree.push_back(
			synthetic( destination + entry.first, entry.second.first, entry.second.second ) );
		if ( hasIdentity( otherBefore, entry.second.first ) &&
			 !hasIdentity( otherAfter, entry.second.first ) )
			reportAt( second, destination + entry.first, efsw::Actions::Add, entry.second );
	}
	for ( const auto& entry : otherBefore ) {
		replay.Entries[other + entry.first] = replayed( entry.second );
		if ( hasIdentity( otherAfter, entry.second.first ) )
			continue;
		reportAt( third, other + entry.first, efsw::Actions::Delete, entry.second );
		// A directory that left other gives up its tree, as the polling backends' watches do.
		if ( entry.second.second ) {
			std::vector<efsw::FileInfoList> tree( 1 );
			const std::string below = entry.first + slash;
			for ( const auto& inside : otherBefore )
				if ( 0 == inside.first.compare( 0, below.size(), below ) )
					tree[0].push_back( synthetic( other + inside.first, inside.second.first,
												  inside.second.second ) );
			third.GiveUp.emplace_back( synthetic( other + entry.first, entry.second.first, true ),
									   std::move( tree ) );
		}
	}
	for ( const auto& entry : otherAfter ) {
		third.Tree.push_back(
			synthetic( other + entry.first, entry.second.first, entry.second.second ) );
		const std::string parent = entry.first.substr( 0, entry.first.rfind( slash[0] ) );
		const bool parentExisted = parent.empty() || otherBefore.count( parent );
		if ( !hasIdentity( otherBefore, entry.second.first ) &&
			 ( Reporting::Entries == reporting || entry.second.second || parentExisted ) )
			reportAt( third, other + entry.first, efsw::Actions::Add, entry.second );
	}
	first.report( slash + "src" + slash, "outer", efsw::Actions::Delete,
				  synthetic( source, outer, true ) );
	first.GiveUp.emplace_back( synthetic( source, outer, true ), std::move( lists ) );
	second.report( slash + "dst" + slash, "outer", efsw::Actions::Add,
				   synthetic( destination, outer, true ) );
	// Twice: a pass may hold a Delete to the next one.
	FakeWatch* watchers[3] = { &first, &second, &third };
	const std::vector<FakeWatch*> scans{ watchers[order[0]], watchers[order[1]],
										 watchers[order[2]] };
	runPass( batch, scans );
	runPass( batch, scans );

	std::string problem;
	for ( const auto& event : listener.Events ) {
		problem = replay.apply( event );
		if ( !problem.empty() )
			break;
	}
	if ( problem.empty() ) {
		std::map<std::string, efsw::FileIdentity> expected;
		expected[slash + "src"] = Unknown;
		expected[slash + "dst"] = Unknown;
		expected[other] = Unknown;
		expected[destination] = outer;
		for ( const auto& entry : after )
			expected[destination + entry.first] = replayed( entry.second );
		for ( const auto& entry : otherAfter )
			expected[other + entry.first] = replayed( entry.second );
		if ( expected.size() != replay.Entries.size() ) {
			problem = "the replayed tree has " + std::to_string( replay.Entries.size() ) +
					  " entries instead of " + std::to_string( expected.size() );
		} else {
			for ( const auto& entry : expected ) {
				auto found = replay.Entries.find( entry.first );
				if ( found == replay.Entries.end() ) {
					problem = "the replayed tree misses " + entry.first;
					break;
				}
				if ( found->second != Unknown && found->second != entry.second ) {
					problem = "the replayed tree has another entry at " + entry.first;
					break;
				}
			}
		}
	}
	if ( !problem.empty() ) {
		printf( "%s, scanned %d%d%d: %s\n", scenario.c_str(), order[0], order[1], order[2],
				problem.c_str() );
		auto dump = []( const char* label, const PlainTree& tree ) {
			for ( const auto& entry : tree )
				printf( "  %s %s #%llu%s\n", label, entry.first.c_str(),
						static_cast<unsigned long long>( entry.second.first.second ),
						entry.second.second ? " (directory)" : "" );
		};
		dump( "before", before );
		dump( "after", after );
		dump( "other before", otherBefore );
		dump( "other after", otherAfter );
		for ( const auto& event : listener.Events )
			printf( "  %d %s <- %s\n", (int)event.Action, event.Path.c_str(),
					event.OldPath.c_str() );
	}
	EXPECT_TRUE( problem.empty() );
}

/// checkReplayInOrder(), in every order in which the watches may be scanned.
void checkReplay( const PlainTree& before, const PlainTree& after, int* utest_result,
				  const std::string& scenario, const PlainTree& otherBefore = PlainTree(),
				  const PlainTree& otherAfter = PlainTree(),
				  Reporting reporting = Reporting::Entries ) {
	std::array<int, 3> order{ { 0, 1, 2 } };
	do {
		checkReplayInOrder( before, after, utest_result, scenario, otherBefore, otherAfter,
							reporting, order );
	} while ( std::next_permutation( order.begin(), order.end() ) );
}

std::string at( std::initializer_list<const char*> names ) {
	std::string path;
	for ( const char* name : names )
		path += ReplayTree::slash() + name;
	return path;
}

efsw::FileIdentity id( unsigned long inode ) {
	return efsw::FileIdentity( 1, inode );
}

enum class RemovalBeforeChildDelete { None, Source, Destination };

// Seed 146: a child arrives before its parent leaves. Its move already carried its tree,
// even when its new native snapshot is missing when the parent is compared.
void checkChildArrivalBeforeParentMove(
	bool earlierPass, const std::array<int, 3>& order, int* utest_result, int variant = 0,
	RemovalBeforeChildDelete removal = RemovalBeforeChildDelete::None ) {
	efsw::FileActionBatch batch;
	struct Listener : PathListener {
		efsw::FileActionBatch* Batch;
		efsw::Watcher* Remove{ NULL };
		bool Removed{ false };
		int CallsAfterRemoval{ 0 };

		void handleFileAction( efsw::WatchID id, const std::string& directory,
							   const std::string& filename, efsw::Action action,
							   const std::string& old ) override {
			if ( Removed && id == Remove->ID ) {
				CallsAfterRemoval++;
			}
			PathListener::handleFileAction( id, directory, filename, action, old );
			if ( Remove && !Removed && action == efsw::Actions::Moved && filename == "child" ) {
				Removed = true;
				Batch->forget( Remove );
			}
		}
	} listener;
	listener.Batch = &batch;
	FakeWatch origin( 1, batch, &listener ), parent( 2, batch, &listener ),
		destination( 3, batch, &listener );
	listener.Remove = removal == RemovalBeforeChildDelete::Source		 ? &parent
					  : removal == RemovalBeforeChildDelete::Destination ? &destination
																		 : NULL;
	const std::vector<FakeWatch*> watches{ &origin, &parent, &destination };
	const std::vector<FakeWatch*> scans{ watches[order[0]], watches[order[1]], watches[order[2]] };
	const auto outer = synthetic( at( { "middle", "parent" } ), id( 1 ), true );
	const auto child = synthetic( at( { "origin", "child" } ), id( 2 ), true );
	const auto leaf = synthetic( child.Filepath + at( { "file" } ), id( 3 ), false );
	const auto gone = synthetic( child.Filepath + at( { "gone" } ), id( 4 ), false );
	const auto added = synthetic( child.Filepath + at( { "new" } ), id( 5 ), false );
	const auto later = synthetic( child.Filepath + at( { "later" } ), id( 6 ), false );
	const auto arrived = at( child, at( { "middle", "parent", "child" } ) );
	const auto moved = at( child, at( { "destination", "parent", "child" } ) );
	auto priorEntry = child;
	if ( variant == 4 ) {
		priorEntry.Permissions = 0100644;
	}
	parent.report( at( { "middle", "parent" } ) + ReplayTree::slash(), "child", efsw::Actions::Add,
				   priorEntry );
	if ( earlierPass ) {
		runPass( batch, scans );
		ASSERT_EQ( 1u, listener.Events.size() );
	}
	origin.report( at( { "origin" } ) + ReplayTree::slash(), "child", efsw::Actions::Delete,
				   child );
	efsw::FileInfoList contents;
	if ( !earlierPass ) {
		contents.push_back( leaf );
		if ( variant != 0 ) {
			contents.push_back( gone );
		}
	}
	if ( variant == 2 ) {
		// Generic fallback children may have emptied their snapshots into collected Deletes.
		for ( const auto& entry : contents ) {
			origin.report( efsw::FileSystem::pathRemoveFileName( entry.Filepath ),
						   efsw::FileSystem::fileNameFromPath( entry.Filepath ),
						   efsw::Actions::Delete, entry );
		}
		origin.GiveUp.emplace_back( child, std::vector<efsw::FileInfoList>{ {} } );
	} else if ( variant == 5 ) {
		// Native children can inherit their evidence from one enclosing tree. Its sorted
		// range includes a slash-terminated child root, but must exclude prefix siblings.
		contents.push_back( at( child, child.Filepath + ReplayTree::slash() ) );
		contents.push_back( synthetic( at( { "origin", "child-x" } ), id( 31 ), true ) );
		contents.push_back( synthetic( at( { "origin", "child.txt" } ), id( 32 ), false ) );
		const auto sourceRoot = synthetic( at( { "origin" } ), id( 30 ), true );
		origin.report( ReplayTree::slash(), "origin", efsw::Actions::Delete, sourceRoot );
		origin.GiveUp.emplace_back( sourceRoot, std::vector<efsw::FileInfoList>{ contents } );
	} else {
		origin.GiveUp.emplace_back( child, std::vector<efsw::FileInfoList>{ contents } );
	}
	if ( variant != 3 ) {
		parent.MissingTrees.insert( arrived.Filepath );
	} else {
		// This child has a comparison of its own. Its reported changes precede the
		// parent's move, and only the later file is new to the parent's comparison.
		parent.Tree = { at( leaf, arrived.Filepath + at( { "renamed" } ) ),
						at( added, arrived.Filepath + at( { "new" } ) ) };
	}
	parent.report( at( { "middle" } ) + ReplayTree::slash(), "parent", efsw::Actions::Delete,
				   outer );
	parent.GiveUp.emplace_back(
		outer, std::vector<efsw::FileInfoList>{ { at( priorEntry, arrived.Filepath ) } } );
	destination.Tree = { moved };
	if ( !earlierPass ) {
		destination.Tree.push_back(
			at( leaf, moved.Filepath + at( { variant == 0 ? "file" : "renamed" } ) ) );
		if ( variant != 0 ) {
			destination.Tree.push_back( at( added, moved.Filepath + at( { "new" } ) ) );
		}
		if ( variant == 3 ) {
			destination.Tree.push_back( at( later, moved.Filepath + at( { "later" } ) ) );
		}
	}
	destination.report( at( { "destination" } ) + ReplayTree::slash(), "parent", efsw::Actions::Add,
						outer );
	if ( earlierPass ) {
		destination.report(
			moved.Filepath.substr( 0, moved.Filepath.rfind( ReplayTree::slash() ) + 1 ), "child",
			efsw::Actions::Add, child );
	}
	runPass( batch, scans );
	runPass( batch, scans );
	ReplayTree replay;
	for ( const auto& root : { at( { "origin" } ), at( { "middle" } ), at( { "destination" } ) } )
		replay.Entries[root] = Unknown;
	replay.Entries[outer.Filepath] = outer.identity();
	replay.Entries[child.Filepath] = child.identity();
	if ( !earlierPass ) {
		replay.Entries[leaf.Filepath] = leaf.identity();
		if ( variant != 0 ) {
			replay.Entries[gone.Filepath] = gone.identity();
		}
	}
	if ( variant == 5 ) {
		replay.Entries[at( { "origin", "child-x" } )] = id( 31 );
		replay.Entries[at( { "origin", "child.txt" } )] = id( 32 );
	}
	std::string problem;
	for ( const auto& event : listener.Events ) {
		problem = replay.apply( event );
		if ( !problem.empty() ) {
			break;
		}
	}
	if ( !problem.empty() ) {
		printf( "earlier pass=%d variant=%d scan=%d%d%d: %s\n", earlierPass, variant, order[0],
				order[1], order[2], problem.c_str() );
		for ( const auto& event : listener.Events ) {
			printf( "  %d %s <- %s\n", static_cast<int>( event.Action ), event.Path.c_str(),
					event.OldPath.c_str() );
		}
	}
	EXPECT_STREQ( "", problem.c_str() );
	EXPECT_EQ( 0, listener.CallsAfterRemoval );
	if ( removal == RemovalBeforeChildDelete::Destination ) {
		EXPECT_TRUE( listener.Removed );
		EXPECT_EQ( 2u, listener.Events.size() );
		EXPECT_EQ( 3u, replay.Entries.size() );
		return;
	}
	if ( removal == RemovalBeforeChildDelete::Source ) {
		EXPECT_TRUE( listener.Removed );
	}
	if ( !earlierPass ) {
		EXPECT_EQ( variant == 0 ? 2u : variant == 3 || variant == 5 ? 6u : 5u,
				   listener.Events.size() );
		for ( const auto& entry : destination.Tree ) {
			EXPECT_EQ( 1u, replay.Entries.count( entry.Filepath ) );
		}
		EXPECT_EQ( destination.Tree.size() + ( variant == 5 ? 3u : 4u ), replay.Entries.size() );
	} else {
		// The earlier directory Add already reported its root. Its delayed source Delete
		// must not become a move onto the root that the parent just carried.
		bool childMoved = false;
		for ( const auto& event : listener.Events ) {
			childMoved |= event.Action == efsw::Actions::Moved && event.Path == moved.Filepath;
		}
		EXPECT_EQ( variant == 4, childMoved );
		EXPECT_EQ( variant == 4 ? 4u : 3u, listener.Events.size() );
		EXPECT_EQ( 5u, replay.Entries.size() );
	}
}

// Seed 146, round 3: discovery reports descendants before their parent moves, but the
// parent's source snapshots are incomplete. Those earlier Adds are already known to the
// listener and must not be synthesized again at the parent's destination.
void checkArrivalBeforeParentMove( int scenario, int* utest_result ) {
	efsw::FileActionBatch batch;
	PathListener listener;
	FakeWatch watch( 1, batch, &listener );
	const auto parent = synthetic( at( { "dst", "parent" } ), id( 1 ), true );
	const auto tree = synthetic( at( { "dst", "parent", "tree" } ), id( 2 ), true );
	const auto nested = synthetic( at( { "dst", "parent", "tree", "nested" } ), id( 3 ), true );
	const auto leaf = synthetic( nested.Filepath + at( { "file" } ), id( 4 ), false );
	watch.Tree = { at( tree, at( { "dst", "next", "tree" } ) ),
				   at( nested, at( { "dst", "next", "tree", "nested" } ) ) };
	watch.report( at( { "dst", "parent" } ) + ReplayTree::slash(), "tree", efsw::Actions::Add,
				  tree );
	watch.report( at( { "dst", "parent", "tree" } ) + ReplayTree::slash(), "nested",
				  efsw::Actions::Add, nested );
	if ( scenario == 3 || scenario == 4 ) {
		watch.Next.back().Info.Device = watch.Next.back().Info.Inode = 0;
		watch.Next.back().Info.Permissions = 0;
		watch.Next.back().Info.Filepath += ReplayTree::slash();
	}
	if ( scenario == 2 || scenario == 4 || scenario == 6 ) {
		watch.report( nested.Filepath + ReplayTree::slash(), "file", efsw::Actions::Add, leaf );
		watch.Tree.push_back( at( leaf, at( { "dst", "next", "tree", "nested", "file" } ) ) );
	}
	std::vector<efsw::FileInfoList> evidence{ { tree } };
	if ( scenario == 1 || scenario == 6 ) {
		watch.report( at( { "dst", "parent", "tree" } ) + ReplayTree::slash(), "nested",
					  efsw::Actions::Delete, nested );
		evidence[0].push_back( nested );
		watch.Tree.resize( 1 );
		if ( scenario == 6 ) {
			evidence[0].push_back( leaf );
			const auto replacement = synthetic( nested.Filepath, nested.identity(), false );
			watch.report( at( { "dst", "parent", "tree" } ) + ReplayTree::slash(), "nested",
						  efsw::Actions::Add, replacement );
			watch.Tree.push_back( at( replacement, at( { "dst", "next", "tree", "nested" } ) ) );
		}
	} else if ( scenario == 2 ) {
		watch.report( at( { "dst", "parent", "tree" } ) + ReplayTree::slash(), "renamed",
					  efsw::Actions::Moved, nested );
		watch.Next.back().Old = "nested";
		watch.Tree[1] = at( nested, at( { "dst", "next", "tree", "renamed" } ) );
		watch.Tree[2] = at( leaf, at( { "dst", "next", "tree", "renamed", "file" } ) );
	} else if ( scenario == 4 ) {
		// The unknown directory disappears during the parent's move; its known file survives
		// elsewhere. The planner must move that file out before deleting the directory.
		watch.Tree = { at( tree, at( { "dst", "next", "tree" } ) ),
					   at( leaf, at( { "dst", "next", "tree", "kept" } ) ) };
	} else if ( scenario == 5 ) {
		watch.report( at( { "dst", "parent2" } ) + ReplayTree::slash(), "sibling",
					  efsw::Actions::Add, synthetic( "", id( 5 ), false ) );
	}
	watch.report( at( { "dst" } ) + ReplayTree::slash(), "next", efsw::Actions::Add, parent );
	for ( const auto& entry : watch.Tree )
		if ( entry.isDirectory() )
			watch.report( efsw::FileSystem::pathRemoveFileName( entry.Filepath ),
						  efsw::FileSystem::fileNameFromPath( entry.Filepath ), efsw::Actions::Add,
						  entry );
	watch.report( at( { "dst" } ) + ReplayTree::slash(), "parent", efsw::Actions::Delete, parent );
	watch.GiveUp.emplace_back( parent, std::move( evidence ) );
	runPass( batch, { &watch } );
	runPass( batch, { &watch } );
	ReplayTree replay;
	replay.Entries[at( { "dst" } )] = Unknown;
	replay.Entries[parent.Filepath] = parent.identity();
	if ( scenario == 5 )
		replay.Entries[at( { "dst", "parent2" } )] = Unknown;
	for ( auto event : listener.Events ) {
		if ( event.Action == efsw::Actions::Moved && !event.OldPath.empty() &&
			 event.OldPath[0] != efsw::FileSystem::getOSSlash() &&
			 !( event.OldPath.size() > 1 && event.OldPath[1] == ':' ) )
			event.OldPath = efsw::FileSystem::pathRemoveFileName( event.Path ) + event.OldPath;
		const std::string problem = replay.apply( event );
		EXPECT_STREQ( "", problem.c_str() );
	}
	const size_t expected[] = { 3, 4, 5, 3, 6, 4, 6 };
	ASSERT_EQ( expected[scenario], listener.Events.size() );
	EXPECT_EQ( efsw::Actions::Add, listener.Events[0].Action );
	EXPECT_EQ( efsw::Actions::Add, listener.Events[1].Action );
	EXPECT_EQ( 0u, replay.Entries.count( parent.Filepath ) );
	EXPECT_EQ( 1u, replay.Entries.count( at( { "dst", "next" } ) ) );
	for ( const auto& entry : watch.Tree )
		EXPECT_EQ( 1u, replay.Entries.count( entry.Filepath ) );
	EXPECT_EQ( watch.Tree.size() + 2u + ( scenario == 5 ? 2u : 0u ), replay.Entries.size() );
}

// Seed 370: a directory leaves all watches in one pass; its parent moves in the next while
// a file returns from the departed directory. Its released Delete waits for the file, but
// must still name a path the consumer knows when the parent is moved to another registration.
void checkReleasedChildDelete( bool queuedMove, RemovalBeforeChildDelete removal, int* utest_result,
							   const std::array<int, 3>& order = { { 0, 1, 2 } },
							   bool returnInside = false ) {
	efsw::FileActionBatch batch;
	struct Listener : PathListener {
		efsw::FileActionBatch* Batch;
		efsw::Watcher* Removed{ NULL };

		void handleFileAction( efsw::WatchID watch, const std::string& directory,
							   const std::string& filename, efsw::Action action,
							   const std::string& old ) override {
			PathListener::handleFileAction( watch, directory, filename, action, old );
			if ( Removed ) {
				Batch->forget( Removed );
				Removed = NULL;
			}
		}
	} listener;
	listener.Batch = &batch;
	FakeWatch destination( 1, batch, &listener );
	FakeWatch source( 2, batch, &listener );
	FakeWatch other( 3, batch, &listener );
	const std::vector<FakeWatch*> watches{ &destination, &source, &other };
	const std::string from = at( { "src", "outer" } );
	const std::string child = from + at( { "inner" } );
	const std::string to = at( { "dst", "outer" } );
	const std::string returned = returnInside ? to + at( { "file" } ) : at( { "other", "file" } );
	const std::string unrelated = at( { "src", "unrelated" } );
	const std::string relocated = at( { "other", "unrelated" } );
	const std::pair<efsw::FileIdentity, bool> outer{ id( 10 ), true };
	const std::pair<efsw::FileIdentity, bool> inner{ id( 11 ), true };
	const std::pair<efsw::FileIdentity, bool> leaf{ id( 12 ), false };
	const std::pair<efsw::FileIdentity, bool> crossing{ id( 13 ), false };
	ReplayTree replay;
	for ( const std::string& root : { at( { "src" } ), at( { "dst" } ), at( { "other" } ) } )
		replay.Entries[root] = Unknown;
	replay.Entries[from] = replayed( outer );
	replay.Entries[child] = replayed( inner );
	replay.Entries[child + at( { "file" } )] = replayed( leaf );
	if ( queuedMove ) {
		replay.Entries[unrelated] = replayed( crossing );
		reportAt( source, unrelated, efsw::Actions::Delete, crossing );
	}
	reportAt( source, child, efsw::Actions::Delete, inner );
	reportAt( source, child + at( { "file" } ), efsw::Actions::Delete, leaf );
	runPass( batch, watches );
	ASSERT_EQ( 0u, listener.Events.size() );

	listener.Removed = removal == RemovalBeforeChildDelete::Source		  ? &source
					   : removal == RemovalBeforeChildDelete::Destination ? &destination
																		  : NULL;
	reportAt( destination, to, efsw::Actions::Add, outer );
	reportAt( source, from, efsw::Actions::Delete, outer );
	reportAt( returnInside ? destination : other, returned, efsw::Actions::Add, leaf );
	if ( queuedMove )
		reportAt( other, relocated, efsw::Actions::Add, crossing );
	const std::vector<FakeWatch*> scans{ watches[order[0]], watches[order[1]], watches[order[2]] };
	runPass( batch, scans );
	runPass( batch, scans );
	if ( removal == RemovalBeforeChildDelete::Source ) {
		// Removing the source cancels its pending Deletes, but not moves into other watches.
		ASSERT_EQ( 2u, listener.Events.size() );
		EXPECT_EQ( efsw::Actions::Moved, listener.Events[0].Action );
		EXPECT_EQ( efsw::Actions::Moved, listener.Events[1].Action );
		EXPECT_STREQ( returned.c_str(), listener.Events[0].Path.c_str() );
		EXPECT_STREQ( to.c_str(), listener.Events[1].Path.c_str() );
		return;
	}
	std::string problem;
	for ( const auto& event : listener.Events ) {
		problem = replay.apply( event );
		if ( !problem.empty() )
			break;
	}
	if ( !problem.empty() ) {
		for ( const auto& event : listener.Events )
			printf( "  %d %s <- %s\n", (int)event.Action, event.Path.c_str(),
					event.OldPath.c_str() );
	}
	EXPECT_STREQ( "", problem.c_str() );
	const bool destinationRemoved = removal == RemovalBeforeChildDelete::Destination;
	EXPECT_EQ( 5u + queuedMove - destinationRemoved, replay.Entries.size() );
	for ( const std::string& path :
		  { at( { "src" } ), at( { "dst" } ), at( { "other" } ), returned } )
		EXPECT_EQ( 1u, replay.Entries.count( path ) );
	EXPECT_EQ( destinationRemoved ? 0u : 1u, replay.Entries.count( to ) );
	if ( queuedMove )
		EXPECT_EQ( 1u, replay.Entries.count( relocated ) );
}

} // namespace

UTEST( FileActionBatch, EarlierChildMoveCarriesItsContentsThroughAParentMove ) {
	std::array<int, 3> order{ { 0, 1, 2 } };
	do {
		checkChildArrivalBeforeParentMove( false, order, utest_result );
	} while ( std::next_permutation( order.begin(), order.end() ) );
}

UTEST( FileActionBatch, DelayedSourceDoesNotMoveOntoAnArrivalCarriedByItsParent ) {
	std::array<int, 3> order{ { 0, 1, 2 } };
	do {
		checkChildArrivalBeforeParentMove( true, order, utest_result );
	} while ( std::next_permutation( order.begin(), order.end() ) );
}

UTEST( FileActionBatch, AnEntryOfAnotherKindDoesNotHideAChildMove ) {
	std::array<int, 3> order{ { 0, 1, 2 } };
	do {
		checkChildArrivalBeforeParentMove( true, order, utest_result, 4 );
	} while ( std::next_permutation( order.begin(), order.end() ) );
}

UTEST( FileActionBatch, EarlierChildMovePreservesChangesInsideItsTree ) {
	for ( int variant : { 1, 2, 3, 5 } ) {
		std::array<int, 3> order{ { 0, 1, 2 } };
		do {
			checkChildArrivalBeforeParentMove( false, order, utest_result, variant );
		} while ( std::next_permutation( order.begin(), order.end() ) );
	}
}

UTEST( FileActionBatch, RemovalDuringAChildMoveCancelsItsParentsPendingEvents ) {
	for ( auto removal :
		  { RemovalBeforeChildDelete::Source, RemovalBeforeChildDelete::Destination } ) {
		std::array<int, 3> order{ { 0, 1, 2 } };
		do {
			checkChildArrivalBeforeParentMove( false, order, utest_result, 0, removal );
		} while ( std::next_permutation( order.begin(), order.end() ) );
	}
}

UTEST( FileActionBatch, SourceEvidenceIndexHandlesSeparatorsAndReplacement ) {
	struct Batch : efsw::FileActionBatch {
		using efsw::FileActionBatch::sourceEntryAt;
	} batch;
	const auto parent = synthetic( at( { "src", "parent" } ), id( 1 ), true );
	auto child =
		synthetic( parent.Filepath + at( { "child" } ) + ReplayTree::slash(), id( 2 ), true );
	batch.addSourceTree(
		parent, { { child, synthetic( parent.Filepath + at( { "child-x" } ), id( 3 ), true ),
					synthetic( parent.Filepath + at( { "child.txt" } ), id( 4 ), false ) } } );
	const auto destination = at( { "dst", "parent" } );
	const auto path = destination + at( { "child" } );
	const auto* found =
		batch.sourceEntryAt( parent.identity(), parent.Filepath, destination, path );
	ASSERT_NE( nullptr, found );
	EXPECT_TRUE( found->identity() == child.identity() );
	child.Inode = 5;
	batch.addSourceTree( parent, { { child } } );
	found = batch.sourceEntryAt( parent.identity(), parent.Filepath, destination, path );
	ASSERT_NE( nullptr, found );
	EXPECT_TRUE( found->identity() == child.identity() );
	EXPECT_EQ( nullptr, batch.sourceEntryAt( parent.identity(), parent.Filepath, destination,
											 at( { "dst", "parent2", "child" } ) ) );
}

UTEST( FileActionBatch, ArrivalsBeforeMovingAParentAreNotReportedAgain ) {
	for ( int scenario = 0; scenario < 7; ++scenario )
		checkArrivalBeforeParentMove( scenario, utest_result );
}

UTEST( FileActionBatch, MovingAParentWaitsForItsEarlierSourceArrivals ) {
	efsw::FileActionBatch batch;
	PathListener listener;
	FakeWatch source( 1, batch, &listener ), destination( 2, batch, &listener ),
		other( 3, batch, &listener );
	const auto parent = synthetic( at( { "src", "parent" } ), id( 1 ), true );
	const auto tree = synthetic( parent.Filepath + at( { "tree" } ), id( 2 ), true );
	const auto nested = synthetic( tree.Filepath + at( { "nested" } ), id( 3 ), true );
	const auto blocker = synthetic( at( { "src", "blocker" } ), id( 4 ), false );
	source.report( at( { "src" } ) + ReplayTree::slash(), "blocker", efsw::Actions::Delete,
				   blocker );
	source.report( parent.Filepath + ReplayTree::slash(), "tree", efsw::Actions::Add, tree );
	source.report( tree.Filepath + ReplayTree::slash(), "nested", efsw::Actions::Add, nested );
	source.report( at( { "src" } ) + ReplayTree::slash(), "parent", efsw::Actions::Delete, parent );
	source.GiveUp.emplace_back( parent, std::vector<efsw::FileInfoList>{ { tree } } );
	destination.Tree = { at( tree, at( { "dst", "parent", "tree" } ) ),
						 at( nested, at( { "dst", "parent", "tree", "nested" } ) ) };
	destination.report( at( { "dst" } ) + ReplayTree::slash(), "parent", efsw::Actions::Add,
						parent );
	other.report( at( { "other" } ) + ReplayTree::slash(), "blocker", efsw::Actions::Add, blocker );
	runPass( batch, { &source, &destination, &other } );
	runPass( batch, { &source, &destination, &other } );
	ReplayTree replay;
	for ( const auto& root : { at( { "src" } ), at( { "dst" } ), at( { "other" } ) } )
		replay.Entries[root] = Unknown;
	replay.Entries[parent.Filepath] = parent.identity();
	replay.Entries[blocker.Filepath] = blocker.identity();
	for ( auto event : listener.Events ) {
		const std::string problem = replay.apply( event );
		EXPECT_STREQ( "", problem.c_str() );
	}
	ASSERT_EQ( 4u, listener.Events.size() );
	EXPECT_EQ( efsw::Actions::Moved, listener.Events[0].Action );
	EXPECT_EQ( efsw::Actions::Add, listener.Events[1].Action );
	EXPECT_EQ( efsw::Actions::Add, listener.Events[2].Action );
	EXPECT_EQ( efsw::Actions::Moved, listener.Events[3].Action );
}

UTEST( FileActionBatch, ReleasedChildDeleteRemainsValidWhenItsParentMoves ) {
	checkReleasedChildDelete( false, RemovalBeforeChildDelete::None, utest_result );
}

UTEST( FileActionBatch, ReleasedChildDeleteBehindAnotherMoveRemainsValid ) {
	checkReleasedChildDelete( true, RemovalBeforeChildDelete::None, utest_result );
}

UTEST( FileActionBatch, RemovingSourceWhileItsChildDeleteBlocksItsMove ) {
	checkReleasedChildDelete( false, RemovalBeforeChildDelete::Source, utest_result );
}

UTEST( FileActionBatch, RemovingDestinationWhileAChildDeleteBlocksItsMove ) {
	checkReleasedChildDelete( false, RemovalBeforeChildDelete::Destination, utest_result );
}

UTEST( FileActionBatch, ReleasedChildDeleteDependenciesInEveryScanOrder ) {
	std::array<int, 3> order{ { 0, 1, 2 } };
	do {
		checkReleasedChildDelete( false, RemovalBeforeChildDelete::None, utest_result, order );
		checkReleasedChildDelete( true, RemovalBeforeChildDelete::None, utest_result, order );
		checkReleasedChildDelete( false, RemovalBeforeChildDelete::Source, utest_result, order );
		checkReleasedChildDelete( false, RemovalBeforeChildDelete::Destination, utest_result,
								  order );
		// Returning into the parent's destination creates a dependency cycle. A conservative
		// Delete/Add fallback must still replay correctly, rather than delivering stale paths.
		checkReleasedChildDelete( false, RemovalBeforeChildDelete::None, utest_result, order,
								  true );
	} while ( std::next_permutation( order.begin(), order.end() ) );
}

// The dependency index searches virtual "path + separator" bounds in place. A neighboring
// name must not become a child of the moved directory, including bytes above ASCII: doing so
// makes its Delete block the move while its file's arrival waits behind that move, a cycle.
UTEST( FileActionBatch, PrefixSiblingDeletesDoNotBlockADirectoryMove ) {
	for ( const char* suffix : { "-x", "2", ".txt", "\xc3\xa9" } ) {
		efsw::FileActionBatch batch;
		TestListener listener;
		FakeWatch destination( 1, batch, &listener );
		FakeWatch source( 2, batch, &listener );
		FakeWatch other( 3, batch, &listener );
		const std::vector<FakeWatch*> watches{ &destination, &source, &other };
		const std::string from = at( { "src", "outer" } );
		const std::string sibling = from + suffix + at( { "inner" } );
		const std::string to = at( { "dst", "outer" } );
		const std::pair<efsw::FileIdentity, bool> outer{ id( 10 ), true };
		const std::pair<efsw::FileIdentity, bool> inner{ id( 11 ), true };
		const std::pair<efsw::FileIdentity, bool> leaf{ id( 12 ), false };
		reportAt( source, sibling, efsw::Actions::Delete, inner );
		reportAt( source, sibling + at( { "file" } ), efsw::Actions::Delete, leaf );
		runPass( batch, watches );
		ASSERT_EQ( 0u, listener.getEventCount() );
		reportAt( destination, to, efsw::Actions::Add, outer );
		reportAt( destination, to + at( { "file" } ), efsw::Actions::Add, leaf );
		reportAt( source, from, efsw::Actions::Delete, outer );
		runPass( batch, watches );
		runPass( batch, watches );
		EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "outer" ) );
		EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "file" ) );
		EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Delete, "inner" ) );
	}
}

// Changes that depend on one another inside a moved tree are delivered in an order a listener
// can apply: a directory replaced by a new one at its path, with its file moved into the new
// one; a chain of renames; swapped files; swapped directories; a directory deleted after an entry
// moved out of it; and a directory moved into a directory that moved.
UTEST( FileActionBatch, ChangesInsideAMovedTreeReplayInOrder ) {
	// inner renamed to z, a new inner created, and z/file moved into it.
	checkReplay( { { at( { "inner" } ), { id( 10 ), true } },
				   { at( { "inner", "file" } ), { id( 11 ), false } } },
				 { { at( { "z" } ), { id( 10 ), true } },
				   { at( { "inner" } ), { id( 12 ), true } },
				   { at( { "inner", "file" } ), { id( 11 ), false } } },
				 utest_result, "replaced directory" );
	// b renamed to c, then a to b.
	checkReplay( { { at( { "a" } ), { id( 10 ), false } }, { at( { "b" } ), { id( 11 ), false } } },
				 { { at( { "b" } ), { id( 10 ), false } }, { at( { "c" } ), { id( 11 ), false } } },
				 utest_result, "chain" );
	// a and b swapped.
	checkReplay( { { at( { "a" } ), { id( 10 ), false } }, { at( { "b" } ), { id( 11 ), false } } },
				 { { at( { "a" } ), { id( 11 ), false } }, { at( { "b" } ), { id( 10 ), false } } },
				 utest_result, "swapped files" );
	// Directories x and y swapped, with a file each.
	checkReplay( { { at( { "x" } ), { id( 10 ), true } },
				   { at( { "x", "f" } ), { id( 11 ), false } },
				   { at( { "y" } ), { id( 12 ), true } },
				   { at( { "y", "g" } ), { id( 13 ), false } } },
				 { { at( { "y" } ), { id( 10 ), true } },
				   { at( { "y", "f" } ), { id( 11 ), false } },
				   { at( { "x" } ), { id( 12 ), true } },
				   { at( { "x", "g" } ), { id( 13 ), false } } },
				 utest_result, "swapped directories" );
	// d/keep moved out, then d deleted with d/gone.
	checkReplay( { { at( { "d" } ), { id( 10 ), true } },
				   { at( { "d", "keep" } ), { id( 11 ), false } },
				   { at( { "d", "gone" } ), { id( 12 ), false } } },
				 { { at( { "keep" } ), { id( 11 ), false } } }, utest_result, "deleted directory" );
	// p renamed to q, then r moved into q.
	checkReplay(
		{ { at( { "p" } ), { id( 10 ), true } }, { at( { "r" } ), { id( 11 ), true } } },
		{ { at( { "q" } ), { id( 10 ), true } }, { at( { "q", "r" } ), { id( 11 ), true } } },
		utest_result, "into a moved directory" );
	// a moved into b, then b moved into a's old place: a/b swapped with nesting.
	checkReplay(
		{ { at( { "a" } ), { id( 10 ), true } }, { at( { "a", "b" } ), { id( 11 ), true } } },
		{ { at( { "b" } ), { id( 11 ), true } }, { at( { "b", "a" } ), { id( 10 ), true } } },
		utest_result, "inverted nesting" );
}

// An unrelated Delete holds a move out of the tree, which holds the tree itself. An incoming
// move collected before the tree's Add must wait with it instead of naming a missing parent.
UTEST( FileActionBatch, IncomingMoveWaitsForItsHeldParent ) {
	for ( Reporting reporting : { Reporting::Entries, Reporting::Directories } ) {
		checkReplay( { { at( { "leave" } ), { id( 10 ), false } } },
					 { { at( { "arrived" } ), { id( 11 ), false } } }, utest_result,
					 "incoming move into a held tree",
					 { { at( { "source" } ), { id( 11 ), false } },
					   { at( { "gone" } ), { id( 12 ), false } } },
					 { { at( { "leave" } ), { id( 10 ), false } } }, reporting );
	}
}

// An identity reused by an entry of another kind is another entry: a file deleted, and a
// directory created that reuses its inode, at the same path or another, or the other way round.
UTEST( FileActionBatch, ReusedIdentityOfAnotherKindInsideAMovedTree ) {
	checkReplay( { { at( { "item" } ), { id( 10 ), false } } },
				 { { at( { "item" } ), { id( 10 ), true } } }, utest_result,
				 "file replaced by a directory" );
	checkReplay( { { at( { "item" } ), { id( 10 ), true } },
				   { at( { "item", "inside" } ), { id( 11 ), false } } },
				 { { at( { "item" } ), { id( 10 ), false } } }, utest_result,
				 "directory replaced by a file" );
	checkReplay( { { at( { "a" } ), { id( 10 ), false } } },
				 { { at( { "b" } ), { id( 10 ), true } } }, utest_result,
				 "file deleted, directory created elsewhere" );
	checkReplay(
		{ { at( { "d" } ), { id( 10 ), true } }, { at( { "d", "f" } ), { id( 11 ), false } } },
		{ { at( { "f" } ), { id( 11 ), false } }, { at( { "d" } ), { id( 10 ), false } } },
		utest_result, "directory replaced by a file, its file moved out first" );
	checkReplay( { { at( { "x" } ), { id( 10 ), false } },
				   { at( { "y" } ), { id( 11 ), true } },
				   { at( { "y", "f" } ), { id( 12 ), false } } },
				 { { at( { "y" } ), { id( 10 ), true } },
				   { at( { "y", "f" } ), { id( 12 ), false } },
				   { at( { "x" } ), { id( 11 ), false } } },
				 utest_result, "kinds swapped between two identities" );
}

// The same for the other kinds of entries, whose file types tell them apart: a FIFO deleted and
// a socket created at its path that reuses its inode, and a FIFO deleted and a character device
// created at another path that reuses its inode. A FIFO kept in place is unchanged.
UTEST( FileActionBatch, ReusedIdentityOfAnotherSpecialKind ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	// The file type bits, the same on every platform.
	const unsigned fifo = 010000, characterDevice = 020000, socket = 0140000;
	auto as = []( efsw::FileInfo info, unsigned type ) {
		info.Permissions = type | 0644;
		return info;
	};
	efsw::FileInfo reused = file.make( "outer/reused" );
	efsw::FileInfo moved = file.make( "outer/moved" );
	efsw::FileInfo kept = file.make( "outer/kept" );
	tree.was( as( reused, fifo ), "reused" );
	tree.was( as( moved, fifo ), "moved" );
	tree.was( as( kept, fifo ), "kept" );
	tree.is( second, as( reused, socket ), "reused" );
	tree.is( second, as( moved, characterDevice ), "elsewhere" );
	tree.is( second, as( kept, fifo ), "kept" );
	tree.move( first, second );
	runPass( batch, watches );

	const std::vector<std::pair<efsw::Action, std::string>> expected{
		{ efsw::Actions::Moved, "outer" },
		{ efsw::Actions::Delete, "reused" },
		{ efsw::Actions::Delete, "moved" },
		{ efsw::Actions::Add, "elsewhere" },
		{ efsw::Actions::Add, "reused" } };
	auto events = listener.getEvents();
	ASSERT_EQ( expected.size(), events.size() );
	for ( size_t i = 0; i < expected.size(); i++ ) {
		EXPECT_EQ( expected[i].first, std::get<0>( events[i] ) );
		EXPECT_TRUE( expected[i].second == std::get<1>( events[i] ) );
	}
}

namespace {

void changesAcrossAMovedTree( int* utest_result, Reporting reporting ) {
	auto checkReplay = [&]( const PlainTree& before, const PlainTree& after, int* result,
							const std::string& scenario, const PlainTree& otherBefore = PlainTree(),
							const PlainTree& otherAfter = PlainTree() ) {
		::checkReplay( before, after, result,
					   scenario + ( Reporting::Directories == reporting ? " (directories)" : "" ),
					   otherBefore, otherAfter, reporting );
	};
	// A file moved out to the other registration.
	checkReplay( { { at( { "file" } ), { id( 10 ), false } } }, {}, utest_result, "file out", {},
				 { { at( { "file" } ), { id( 10 ), false } } } );
	// A directory, with its file, moved out; the file inside a renamed one.
	checkReplay( { { at( { "d" } ), { id( 10 ), true } },
				   { at( { "d", "f" } ), { id( 11 ), false } },
				   { at( { "r" } ), { id( 12 ), true } },
				   { at( { "r", "g" } ), { id( 13 ), false } } },
				 { { at( { "r2" } ), { id( 12 ), true } } }, utest_result, "directory out", {},
				 { { at( { "d" } ), { id( 10 ), true } },
				   { at( { "d", "f" } ), { id( 11 ), false } },
				   { at( { "g" } ), { id( 13 ), false } } } );
	// A file moved out of a directory deleted after.
	checkReplay(
		{ { at( { "d" } ), { id( 10 ), true } }, { at( { "d", "f" } ), { id( 11 ), false } } }, {},
		utest_result, "out of a deleted directory", {},
		{ { at( { "f" } ), { id( 11 ), false } } } );
	// A file and a directory, with its file, moved in.
	checkReplay( { { at( { "in" } ), { id( 10 ), true } } },
				 { { at( { "in" } ), { id( 10 ), true } },
				   { at( { "in", "f" } ), { id( 11 ), false } },
				   { at( { "e" } ), { id( 12 ), true } },
				   { at( { "e", "g" } ), { id( 13 ), false } } },
				 utest_result, "into the tree",
				 { { at( { "f" } ), { id( 11 ), false } },
				   { at( { "e" } ), { id( 12 ), true } },
				   { at( { "e", "g" } ), { id( 13 ), false } } },
				 {} );
	// A directory moved out to other, while an unrelated Delete in other holds that move to the
	// next pass.
	checkReplay(
		{ { at( { "n0" } ), { id( 10 ), true } },
		  { at( { "n0", "n3" } ), { id( 13 ), false } },
		  { at( { "n2" } ), { id( 12 ), false } } },
		{ { at( { "m20" } ), { id( 12 ), false } } }, utest_result, "held move out",
		{ { at( { "o0" } ), { id( 14 ), false } }, { at( { "o3" } ), { id( 17 ), true } } },
		{ { at( { "o3" } ), { id( 17 ), true } },
		  { at( { "o3", "n0" } ), { id( 10 ), true } },
		  { at( { "o3", "n0", "n3" } ), { id( 13 ), false } } } );
	// A directory moved out with a directory renamed inside it.
	checkReplay( { { at( { "n0" } ), { id( 10 ), true } },
				   { at( { "n0", "n1" } ), { id( 11 ), true } },
				   { at( { "n0", "n1", "n2" } ), { id( 12 ), false } } },
				 {}, utest_result, "renamed inside a directory moved out", {},
				 { { at( { "n0" } ), { id( 10 ), true } },
				   { at( { "n0", "m19" } ), { id( 11 ), true } },
				   { at( { "n0", "m19", "n2" } ), { id( 12 ), false } } } );
	// A file moved into a directory, which then moves out.
	checkReplay(
		{ { at( { "n1" } ), { id( 11 ), false } }, { at( { "n2" } ), { id( 12 ), true } } }, {},
		utest_result, "into a directory moved out", {},
		{ { at( { "m20" } ), { id( 12 ), true } },
		  { at( { "m20", "m21" } ), { id( 11 ), false } } } );
	// A directory moved out, while entries inside it move out elsewhere.
	checkReplay( { { at( { "n0" } ), { id( 10 ), true } },
				   { at( { "n0", "n5" } ), { id( 15 ), true } },
				   { at( { "n0", "n6" } ), { id( 16 ), false } } },
				 {}, utest_result, "out of a directory moved out",
				 { { at( { "o5" } ), { id( 22 ), true } } },
				 { { at( { "n0" } ), { id( 10 ), true } },
				   { at( { "n6" } ), { id( 16 ), false } },
				   { at( { "o5" } ), { id( 22 ), true } },
				   { at( { "o5", "n5" } ), { id( 15 ), true } } } );
	// A directory moved in from other, a directory moved out of it into the tree, and a file
	// moved in from other into that one.
	checkReplay( { { at( { "n0" } ), { id( 10 ), true } } },
				 { { at( { "n0" } ), { id( 10 ), true } },
				   { at( { "i23" } ), { id( 19 ), true } },
				   { at( { "i23", "o1" } ), { id( 20 ), false } },
				   { at( { "n0", "m26" } ), { id( 22 ), true } },
				   { at( { "n0", "m26", "i24" } ), { id( 21 ), false } } },
				 utest_result, "through a directory moved in",
				 { { at( { "o0" } ), { id( 19 ), true } },
				   { at( { "o0", "o1" } ), { id( 20 ), false } },
				   { at( { "o0", "o3" } ), { id( 22 ), true } },
				   { at( { "o2" } ), { id( 21 ), false } } },
				 {} );
	// A directory moved out to other, with a file deleted inside it: whichever watch is
	// scanned first, its tree is compared.
	checkReplay( { { at( { "inner" } ), { id( 10 ), true } },
				   { at( { "inner", "gone" } ), { id( 11 ), false } } },
				 {}, utest_result, "changed inside a directory moved out", {},
				 { { at( { "inner" } ), { id( 10 ), true } } } );
	// A file moved into the tree from a directory of other, which is deleted after.
	checkReplay( {}, { { at( { "m25" } ), { id( 19 ), false } } }, utest_result,
				 "out of a deleted directory of other",
				 { { at( { "o0" } ), { id( 17 ), true } },
				   { at( { "o0", "o2" } ), { id( 19 ), false } },
				   { at( { "o1" } ), { id( 18 ), false } } },
				 { { at( { "o1" } ), { id( 18 ), false } } } );
	// A directory renamed, next to an entry whose name extends its own.
	checkReplay( { { at( { "inner" } ), { id( 10 ), true } },
				   { at( { "inner", "file" } ), { id( 11 ), false } },
				   { at( { "inner-x" } ), { id( 12 ), false } } },
				 { { at( { "renamed" } ), { id( 10 ), true } },
				   { at( { "renamed", "file" } ), { id( 11 ), false } },
				   { at( { "inner-x" } ), { id( 12 ), false } } },
				 utest_result, "prefix sibling" );
}

} // namespace

// Entries that move between the moved tree and another registration before the next scan, and
// names that extend others: the delivered events still turn every tree into what is on disk,
// whether the watches report each entry that moved, or only directories.
UTEST( FileActionBatch, ChangesAcrossAMovedTreeReplay ) {
	changesAcrossAMovedTree( utest_result, Reporting::Entries );
	changesAcrossAMovedTree( utest_result, Reporting::Directories );
}

// Random trees, changed by random renames, moves, deletions, creations and swaps: the delivered
// events always turn the tree before into the tree after.
UTEST( FileActionBatch, RandomChangesInsideAMovedTreeReplay ) {
	for ( unsigned seed = 1; seed <= 400; seed++ ) {
		std::mt19937 random( seed );
		auto pick = [&random]( size_t count ) {
			return std::uniform_int_distribution<size_t>( 0, count - 1 )( random );
		};
		unsigned long nextInode = 10;
		PlainTree tree;
		std::vector<std::string> directories{ "" };
		const int entries = 3 + static_cast<int>( pick( 12 ) );
		for ( int i = 0; i < entries; i++ ) {
			const bool directory = pick( 3 ) == 0;
			const std::string path = directories[pick( directories.size() )] + ReplayTree::slash() +
									 "n" + std::to_string( i );
			tree[path] = { id( nextInode++ ), directory };
			if ( directory )
				directories.push_back( path );
		}
		const PlainTree before = tree;

		auto parentOf = []( const std::string& path ) {
			return path.substr( 0, path.rfind( efsw::FileSystem::getOSSlash() ) );
		};
		auto isDirectory = [&tree]( const std::string& path ) {
			return path.empty() || ( tree.count( path ) && tree[path].second );
		};
		auto moveTree = [&tree]( const std::string& from, const std::string& to ) {
			PlainTree moved;
			for ( auto it = tree.begin(); it != tree.end(); ) {
				if ( it->first == from ||
					 0 == it->first.compare( 0, from.size() + 1, from + ReplayTree::slash() ) ) {
					moved[to + it->first.substr( from.size() )] = it->second;
					it = tree.erase( it );
				} else {
					++it;
				}
			}
			tree.insert( moved.begin(), moved.end() );
		};
		// The entries deleted so far, whose identities a new entry of the other kind may reuse.
		std::vector<std::pair<efsw::FileIdentity, bool>> deleted;
		const int changes = 1 + static_cast<int>( pick( 6 ) );
		for ( int c = 0; c < changes; c++ ) {
			std::vector<std::string> paths;
			for ( const auto& entry : tree )
				paths.push_back( entry.first );
			std::vector<std::string> targets{ "" };
			for ( const auto& entry : tree )
				if ( entry.second.second )
					targets.push_back( entry.first );
			const size_t kind = pick( 5 );
			if ( paths.empty() || kind == 3 ) {
				// Create, sometimes reusing a deleted entry's identity, with the other kind.
				const std::string path = targets[pick( targets.size() )] + ReplayTree::slash() +
										 "c" + std::to_string( nextInode );
				if ( !deleted.empty() && pick( 2 ) == 0 ) {
					const size_t reused = pick( deleted.size() );
					tree[path] = { deleted[reused].first, !deleted[reused].second };
					deleted.erase( deleted.begin() + reused );
					nextInode++;
					continue;
				}
				const bool directory = pick( 3 ) == 0;
				tree[path] = { id( nextInode++ ), directory };
				continue;
			}
			const std::string from = paths[pick( paths.size() )];
			if ( kind == 2 ) {
				// Delete, with what it holds.
				moveTree( from, ReplayTree::slash() + "deleted" );
				for ( auto it = tree.begin(); it != tree.end(); ) {
					if ( 0 == it->first.compare( 0, 8, ReplayTree::slash() + "deleted" ) ) {
						deleted.push_back( it->second );
						it = tree.erase( it );
					} else {
						++it;
					}
				}
				continue;
			}
			if ( kind == 4 ) {
				// Swap with another entry of the same kind, through a temporary name.
				const std::string other = paths[pick( paths.size() )];
				if ( other == from || tree[other].second != tree[from].second ||
					 0 == other.compare( 0, from.size() + 1, from + ReplayTree::slash() ) ||
					 0 == from.compare( 0, other.size() + 1, other + ReplayTree::slash() ) )
					continue;
				const std::string temporary = parentOf( from ) + ReplayTree::slash() + "tmp";
				if ( tree.count( temporary ) )
					continue;
				moveTree( from, temporary );
				moveTree( other, from );
				moveTree( temporary, other );
				continue;
			}
			// Rename or move, into a directory outside its own tree.
			const std::string into = kind == 0 ? parentOf( from ) : targets[pick( targets.size() )];
			if ( !isDirectory( into ) || into == from ||
				 0 == into.compare( 0, from.size() + 1, from + ReplayTree::slash() ) )
				continue;
			const std::string to = into + ReplayTree::slash() + "m" + std::to_string( nextInode++ );
			moveTree( from, to );
		}
		checkReplay( before, tree, utest_result, "seed " + std::to_string( seed ) );
	}
}

// Random trees in the moved directory and in another registration, with entries moved between
// them besides the changes inside the moved one: the delivered events turn both into what is on
// disk. The fake other watch reports entries arriving and leaving, not changes inside it.
UTEST( FileActionBatch, RandomChangesAcrossAMovedTreeReplay ) {
	const std::string slash = ReplayTree::slash();
	for ( unsigned seed = 1; seed <= 300; seed++ ) {
		std::mt19937 random( seed );
		auto pick = [&random]( size_t count ) {
			return std::uniform_int_distribution<size_t>( 0, count - 1 )( random );
		};
		unsigned long nextInode = 10;
		auto randomTree = [&]( PlainTree& tree, int prefix ) {
			std::vector<std::string> directories{ "" };
			const int entries = 2 + static_cast<int>( pick( 8 ) );
			for ( int i = 0; i < entries; i++ ) {
				const bool directory = pick( 3 ) == 0;
				const std::string path = directories[pick( directories.size() )] + slash +
										 ( prefix ? "o" : "n" ) + std::to_string( i );
				tree[path] = { id( nextInode++ ), directory };
				if ( directory )
					directories.push_back( path );
			}
		};
		PlainTree moved, other;
		randomTree( moved, 0 );
		randomTree( other, 1 );
		const PlainTree before = moved, otherBefore = other;

		// An entry crosses between the trees once at most: more would be a change inside other.
		std::set<efsw::FileIdentity> crossed;
		auto crosses = [&crossed]( const PlainTree& subtree ) {
			for ( const auto& entry : subtree )
				if ( crossed.count( entry.second.first ) )
					return false;
			for ( const auto& entry : subtree )
				crossed.insert( entry.second.first );
			return true;
		};
		auto take = []( PlainTree& tree, const std::string& from, const std::string& slashText ) {
			PlainTree subtree;
			for ( auto it = tree.begin(); it != tree.end(); ) {
				if ( it->first == from ||
					 0 == it->first.compare( 0, from.size() + 1, from + slashText ) ) {
					subtree[it->first.substr( from.size() )] = it->second;
					it = tree.erase( it );
				} else {
					++it;
				}
			}
			return subtree;
		};
		auto put = []( PlainTree& tree, const std::string& to, const PlainTree& subtree ) {
			for ( const auto& entry : subtree )
				tree[to + entry.first] = entry.second;
		};
		auto directoriesOf = []( const PlainTree& tree ) {
			std::vector<std::string> result{ "" };
			for ( const auto& entry : tree )
				if ( entry.second.second )
					result.push_back( entry.first );
			return result;
		};
		const int changes = 1 + static_cast<int>( pick( 6 ) );
		for ( int c = 0; c < changes; c++ ) {
			const size_t kind = pick( 6 );
			if ( kind == 0 || moved.empty() ) {
				// Created in the moved tree.
				auto targets = directoriesOf( moved );
				const std::string path =
					targets[pick( targets.size() )] + slash + "c" + std::to_string( nextInode );
				moved[path] = { id( nextInode++ ), pick( 3 ) == 0 };
				continue;
			}
			std::vector<std::string> paths;
			for ( const auto& entry : moved )
				paths.push_back( entry.first );
			if ( kind == 5 && !other.empty() ) {
				// From other into the moved tree, renamed.
				std::vector<std::string> otherPaths;
				for ( const auto& entry : other )
					otherPaths.push_back( entry.first );
				const std::string from = otherPaths[pick( otherPaths.size() )];
				auto targets = directoriesOf( moved );
				const std::string to =
					targets[pick( targets.size() )] + slash + "i" + std::to_string( nextInode++ );
				PlainTree subtree = take( other, from, slash );
				if ( crosses( subtree ) )
					put( moved, to, subtree );
				else
					put( other, from, subtree );
				continue;
			}
			const std::string from = paths[pick( paths.size() )];
			if ( kind == 1 ) {
				// Deleted, with what it holds.
				take( moved, from, slash );
				continue;
			}
			if ( kind == 4 ) {
				// Out to other, keeping its name, into a directory other had: other reports what
				// arrives there.
				std::vector<std::string> targets{ "" };
				for ( const auto& entry : other )
					if ( entry.second.second && hasIdentity( otherBefore, entry.second.first ) )
						targets.push_back( entry.first );
				const std::string to =
					targets[pick( targets.size() )] + from.substr( from.rfind( slash[0] ) );
				if ( other.count( to ) )
					continue;
				PlainTree subtree = take( moved, from, slash );
				// A directory holding entries no watch knew, as those created after the move,
				// arrives in other reported as a directory only, as one from anywhere else.
				bool known = true;
				for ( const auto& entry : subtree )
					known = known &&
							( subtree.size() == 1 || hasIdentity( before, entry.second.first ) );
				if ( known && crosses( subtree ) )
					put( other, to, subtree );
				else
					put( moved, from, subtree );
				continue;
			}
			// Renamed or moved inside the moved tree.
			auto targets = directoriesOf( moved );
			const std::string into = kind == 2 ? from.substr( 0, from.rfind( slash[0] ) )
											   : targets[pick( targets.size() )];
			if ( into == from || 0 == into.compare( 0, from.size() + 1, from + slash ) )
				continue;
			put( moved, into + slash + "m" + std::to_string( nextInode++ ),
				 take( moved, from, slash ) );
		}
		checkReplay( before, moved, utest_result, "seed " + std::to_string( seed ), otherBefore,
					 other );
		checkReplay( before, moved, utest_result,
					 "seed " + std::to_string( seed ) + " (directories)", otherBefore, other,
					 Reporting::Directories );
	}
}

namespace {

/// A directory moved out to other, held to the next pass by an unrelated Delete in other, with
/// its tree's move, which waits for it, and a listener removes a registration on that Moved
/// event: the source, the destination, or an unrelated one with held events of its own, which
/// come before it. Other still gets the directory.
/// @param removal 0: the source. 1: the destination. 2: the unrelated registration.
void runRemovalWithHeldMoves( int removal, int* utest_result ) {
	const std::string slash = ReplayTree::slash();
	efsw::FileActionBatch batch;
	TestListener sourceListener, otherListener, unrelatedListener, earlierListener;
	RemovingListener destinationListener;
	FakeWatch earlier( 5, batch, &earlierListener );
	FakeWatch unrelated( 4, batch, &unrelatedListener );
	FakeWatch source( 1, batch, &sourceListener );
	FakeWatch destination( 2, batch, &destinationListener );
	FakeWatch other( 3, batch, &otherListener );
	destinationListener.Batch = &batch;
	destinationListener.Removed = removal == 0	 ? static_cast<efsw::Watcher*>( &source )
								  : removal == 1 ? static_cast<efsw::Watcher*>( &destination )
												 : static_cast<efsw::Watcher*>( &unrelated );
	const std::pair<efsw::FileIdentity, bool> outer( id( 1 ), true ), n0( id( 10 ), true ),
		n3( id( 13 ), false ), gone( id( 14 ), false ), lost( id( 30 ), false ),
		seen( id( 31 ), false );
	const std::string src = slash + "src" + slash + "outer";
	const std::string dst = slash + "dst" + slash + "outer";
	const std::string oth = slash + "other";
	std::vector<efsw::FileInfoList> lists( 1 );
	lists[0].push_back( synthetic( src + slash + "n0", n0.first, true ) );
	lists[0].push_back( synthetic( src + slash + "n0" + slash + "n3", n3.first, false ) );
	reportAt( earlier, slash + "early" + slash + "seen", efsw::Actions::Add, seen );
	reportAt( unrelated, slash + "unrelated" + slash + "lost", efsw::Actions::Delete, lost );
	reportAt( source, src + slash + "n0", efsw::Actions::Delete, n0 );
	reportAt( source, src + slash + "n0" + slash + "n3", efsw::Actions::Delete, n3 );
	reportAt( source, src, efsw::Actions::Delete, outer );
	source.GiveUp.emplace_back( synthetic( src, outer.first, true ), std::move( lists ) );
	reportAt( destination, dst, efsw::Actions::Add, outer );
	reportAt( other, oth + slash + "gone", efsw::Actions::Delete, gone );
	reportAt( other, oth + slash + "n0", efsw::Actions::Add, n0 );
	reportAt( other, oth + slash + "n0" + slash + "n3", efsw::Actions::Add, n3 );
	other.Tree.push_back( synthetic( oth + slash + "n0", n0.first, true ) );
	other.Tree.push_back( synthetic( oth + slash + "n0" + slash + "n3", n3.first, false ) );
	const std::vector<FakeWatch*> order{ &earlier, &unrelated, &source, &destination, &other };
	runPass( batch, order );
	runPass( batch, order );

	EXPECT_NE( -1, destinationListener.indexOf( efsw::Actions::Moved, "outer" ) );
	EXPECT_TRUE( otherListener.checkEvent( efsw::Actions::Add, "n0" ) ||
				 otherListener.indexOf( efsw::Actions::Moved, "n0" ) != -1 );
	// The unrelated registration gets nothing after its removal: only its Delete, which came
	// before the Moved event.
	if ( removal == 2 ) {
		EXPECT_GE( 1u, unrelatedListener.getEventCount() );
		if ( 1u == unrelatedListener.getEventCount() )
			EXPECT_EQ( 0, unrelatedListener.indexOf( efsw::Actions::Delete, "lost" ) );
	}
}

} // namespace

// A listener removes a registration while the changes of a moved tree refer to held events:
// the held events stay where they are until the next pass, which still delivers what remains.
UTEST( FileActionBatch, RemovalWithHeldMovesOfATree ) {
	runRemovalWithHeldMoves( 0, utest_result );
	runRemovalWithHeldMoves( 1, utest_result );
	runRemovalWithHeldMoves( 2, utest_result );
}

// Directories may be reported with a final separator, as the generic backend reports them: a
// moved directory does not enclose itself, and a change in its new tree, collected before it,
// follows it.
UTEST( FileActionBatch, DirectoryPathsWithAFinalSeparator ) {
	const std::string slash = ReplayTree::slash();
	efsw::FileActionBatch batch;
	TestListener listener;
	FakeWatch source( 1, batch, &listener );
	FakeWatch destination( 2, batch, &listener );
	const efsw::FileIdentity directory = id( 10 ), file = id( 11 );
	auto withSeparator = [&]( FakeWatch& watch, const std::string& parent, const std::string& name,
							  efsw::Action action ) {
		watch.report( parent, name, action, synthetic( "", directory, true ) );
		watch.Next.back().Info.Filepath = parent + name + slash;
	};
	reportAt( destination, slash + "dst" + slash + "d" + slash + "changed", efsw::Actions::Modified,
			  { file, false } );
	withSeparator( source, slash + "src" + slash, "d", efsw::Actions::Delete );
	withSeparator( destination, slash + "dst" + slash, "d", efsw::Actions::Add );
	runPass( batch, { &source, &destination } );

	auto events = listener.getEvents();
	ASSERT_EQ( 2u, events.size() );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "d" );
	EXPECT_EQ( efsw::Actions::Modified, std::get<0>( events[1] ) );
	EXPECT_TRUE( std::get<1>( events[1] ) == "changed" );
}

namespace {

/// Two moves that wait on each other in a chain: one goes from the first watch to the second,
/// and two goes from the second watch to the third. The second watch reports the Delete of two
/// before the Add of one, so the first watch's events wait for the second watch, which waits
/// for the third. Resolving each move wakes the next registration in the chain, whose events
/// then come before what the third watch reports later.
void reportChainedMoves( FakeWatch& first, FakeWatch& second, FakeWatch& third ) {
	first.report( "/a/", "one", efsw::Actions::Delete, synthetic( "", id( 10 ), false ) );
	first.report( "/a/", "first", efsw::Actions::Modified, synthetic( "", id( 30 ), false ) );
	second.report( "/b/", "two", efsw::Actions::Delete, synthetic( "", id( 11 ), false ) );
	second.report( "/b/", "one", efsw::Actions::Add, synthetic( "", id( 10 ), false ) );
	third.report( "/c/", "two", efsw::Actions::Add, synthetic( "", id( 11 ), false ) );
	third.report( "/c/", "third", efsw::Actions::Modified, synthetic( "", id( 31 ), false ) );
}

/// A directory removed from the first watch after both of its files were moved out of it, one
/// to the second watch and one to the third. Its Delete waits on both moves, and comes right
/// after the second of them, before what the watch of that move reports after it.
void reportDeleteAfterTwoMoves( FakeWatch& first, FakeWatch& second, FakeWatch& third ) {
	const std::string slash = ReplayTree::slash();
	const std::string gone = slash + "a" + slash + "gone" + slash;
	first.report( slash + "a" + slash, "gone", efsw::Actions::Delete,
				  synthetic( "", id( 20 ), true ) );
	first.report( gone, "one", efsw::Actions::Delete, synthetic( "", id( 10 ), false ) );
	first.report( gone, "two", efsw::Actions::Delete, synthetic( "", id( 11 ), false ) );
	second.report( slash + "b" + slash, "one", efsw::Actions::Add,
				   synthetic( "", id( 10 ), false ) );
	second.report( slash + "b" + slash, "second", efsw::Actions::Modified,
				   synthetic( "", id( 31 ), false ) );
	third.report( slash + "c" + slash, "two", efsw::Actions::Add,
				  synthetic( "", id( 11 ), false ) );
	third.report( slash + "c" + slash, "third", efsw::Actions::Modified,
				  synthetic( "", id( 30 ), false ) );
}

void expectEvents( TestListener& listener,
				   const std::vector<std::pair<efsw::Action, std::string>>& expected,
				   int* utest_result ) {
	auto events = listener.getEvents();
	ASSERT_EQ( expected.size(), events.size() );
	for ( size_t i = 0; i < expected.size(); i++ ) {
		EXPECT_EQ( expected[i].first, std::get<0>( events[i] ) );
		EXPECT_TRUE( expected[i].second == std::get<1>( events[i] ) );
	}
}

} // namespace

UTEST( FileActionBatch, ChainedMovesWakeEachWaitingWatch ) {
	efsw::FileActionBatch batch;
	TestListener listener;
	FakeWatch first( 1, batch, &listener );
	FakeWatch second( 2, batch, &listener );
	FakeWatch third( 3, batch, &listener );
	reportChainedMoves( first, second, third );
	runPass( batch, { &first, &second, &third } );

	expectEvents( listener,
				  { { efsw::Actions::Moved, "two" },
					{ efsw::Actions::Moved, "one" },
					{ efsw::Actions::Modified, "first" },
					{ efsw::Actions::Modified, "third" } },
				  utest_result );
}

// The same chain, but the third watch's listener removes the second registration when it
// receives its move: the move into the second watch is canceled, so the first watch, woken
// by the cancellation, gets its file's Delete, before what the third watch reports later.
UTEST( FileActionBatch, RemovingAWatchWhileWakingTheChain ) {
	efsw::FileActionBatch batch;
	RemovingListener listener;
	FakeWatch first( 1, batch, &listener );
	FakeWatch second( 2, batch, &listener );
	FakeWatch third( 3, batch, &listener );
	listener.Batch = &batch;
	listener.Removed = &second;
	reportChainedMoves( first, second, third );
	runPass( batch, { &first, &second, &third } );

	expectEvents( listener,
				  { { efsw::Actions::Moved, "two" },
					{ efsw::Actions::Delete, "one" },
					{ efsw::Actions::Modified, "first" },
					{ efsw::Actions::Modified, "third" } },
				  utest_result );
}

UTEST( FileActionBatch, DeleteWaitsForTwoMovesInScanOrder ) {
	efsw::FileActionBatch batch;
	TestListener listener;
	FakeWatch first( 1, batch, &listener );
	FakeWatch second( 2, batch, &listener );
	FakeWatch third( 3, batch, &listener );
	reportDeleteAfterTwoMoves( first, second, third );
	runPass( batch, { &first, &second, &third } );

	expectEvents( listener,
				  { { efsw::Actions::Moved, "one" },
					{ efsw::Actions::Modified, "second" },
					{ efsw::Actions::Moved, "two" },
					{ efsw::Actions::Delete, "gone" },
					{ efsw::Actions::Modified, "third" } },
				  utest_result );
}

// The same, with the second move's destination scanned, and resolved, first.
UTEST( FileActionBatch, DeleteWaitsForTwoMovesInReverseOrder ) {
	efsw::FileActionBatch batch;
	TestListener listener;
	FakeWatch first( 1, batch, &listener );
	FakeWatch second( 2, batch, &listener );
	FakeWatch third( 3, batch, &listener );
	reportDeleteAfterTwoMoves( first, second, third );
	runPass( batch, { &first, &third, &second } );

	expectEvents( listener,
				  { { efsw::Actions::Moved, "two" },
					{ efsw::Actions::Modified, "third" },
					{ efsw::Actions::Moved, "one" },
					{ efsw::Actions::Delete, "gone" },
					{ efsw::Actions::Modified, "second" } },
				  utest_result );
}

// A directory moved in, held to the next pass, where its watch found a directory inside it
// renamed: compared with the tree it arrived with, which had the renamed directory's entries
// below its old name, only the rename follows the move.
UTEST( FileActionBatch, HeldMoveIsFollowedByARenameOfADirectoryInsideIt ) {
	efsw::FileActionBatch batch;
	TestListener listener;
	FakeWatch first( 1, batch, &listener );
	FakeWatch second( 2, batch, &listener );
	FakeWatch third( 3, batch, &listener );
	std::vector<FakeWatch*> watches{ &first, &second, &third };
	efsw::FileInfo outer = synthetic( slashes( "/src/outer" ), id( 1001 ), true );
	efsw::FileInfo inner = synthetic( slashes( "/src/outer/inner" ), id( 1002 ), true );
	efsw::FileInfo file = synthetic( slashes( "/src/outer/inner/f" ), id( 1003 ), false );
	second.Tree = { at( inner, "/dst/outer/inner" ), at( file, "/dst/outer/inner/f" ) };
	std::vector<efsw::FileInfoList> evidence( 1 );
	evidence[0] = { inner, file };
	first.GiveUp.emplace_back( outer, std::move( evidence ) );
	first.report( "/src/", "outer", efsw::Actions::Delete, outer );
	// Held: the destination's watch was scanned first, so the move waits for a rescan.
	second.report( "/dst/", "unrelated", efsw::Actions::Delete,
				   synthetic( "", id( 1004 ), false ) );
	second.report( "/dst/", "outer", efsw::Actions::Add, outer );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	second.Tree = { at( inner, "/dst/outer/renamed" ), at( file, "/dst/outer/renamed/f" ) };
	second.report( "/dst/outer/", "renamed", efsw::Actions::Moved, inner );
	second.Next.back().Old = "inner";
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 3u, events.size() );
	EXPECT_EQ( efsw::Actions::Delete, std::get<0>( events[0] ) );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[1] ) );
	EXPECT_TRUE( std::get<1>( events[1] ) == "outer" );
	EXPECT_EQ( efsw::Actions::Moved, std::get<0>( events[2] ) );
	EXPECT_TRUE( std::get<1>( events[2] ) == "renamed" );
	EXPECT_TRUE( std::get<2>( events[2] ) == "inner" );
}

// A directory left the watches, its Deletes held to the next pass with a file inside it. There,
// the file comes back, after a Delete that holds its watch again: the move would be held with
// it, out of a directory the listener was told is gone. It falls apart: the file's Delete is
// delivered with the directory, and the file arrives on the next pass, as an Add.
UTEST( FileActionBatch, MoveOutOfADeliveredDirectoryIsNotHeld ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "n10", true );
	efsw::FileInfo inner = file.make( "n10/d", true );
	efsw::FileInfo moved = file.make( "n10/d/f" );
	efsw::FileInfo gone = file.make( "n14" );
	second.report( "/b/", "n10", efsw::Actions::Delete, directory );
	second.report( "/b/n10/", "d", efsw::Actions::Delete, inner );
	second.report( "/b/n10/d/", "f", efsw::Actions::Delete, moved );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	second.report( "/b/", "n14", efsw::Actions::Delete, gone );
	second.report( "/b/n27/", "n44", efsw::Actions::Add, moved );
	runPass( batch, watches );
	runPass( batch, watches );

	auto events = listener.getEvents();
	ASSERT_EQ( 5u, events.size() );
	EXPECT_EQ( efsw::Actions::Delete, std::get<0>( events[0] ) );
	EXPECT_TRUE( std::get<1>( events[0] ) == "n10" );
	EXPECT_EQ( efsw::Actions::Delete, std::get<0>( events[2] ) );
	EXPECT_TRUE( std::get<1>( events[2] ) == "f" );
	EXPECT_EQ( efsw::Actions::Delete, std::get<0>( events[3] ) );
	EXPECT_TRUE( std::get<1>( events[3] ) == "n14" );
	EXPECT_EQ( efsw::Actions::Add, std::get<0>( events[4] ) );
	EXPECT_TRUE( std::get<1>( events[4] ) == "n44" );
}

// Two moves wait for each other: each registration's events wait behind a move into the other.
// The moves are split into their halves; one of them left a directory renamed after it, whose
// tree's changes then do not report it leaving a second time.
UTEST( FileActionBatch, SplitMoveOutOfAMovedTreeIsReportedOnce ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "p", true );
	efsw::FileInfo left = file.make( "p/m" );
	efsw::FileInfo kept = file.make( "p/k" );
	efsw::FileInfo crossing = file.make( "f" );
	std::vector<efsw::FileInfoList> before( 1 );
	before[0] = { at( left, "/a/p/m" ), at( kept, "/a/p/k" ) };
	first.GiveUp.emplace_back( at( directory, "/a/p" ), std::move( before ) );
	first.Tree = { at( kept, "/a/q/p/k" ) };
	first.report( "/a/", "p", efsw::Actions::Delete, directory );
	first.report( "/a/p/", "k", efsw::Actions::Delete, kept );
	first.report( "/a/p/", "m", efsw::Actions::Delete, left );
	first.report( "/a/q/", "p", efsw::Actions::Add, directory );
	first.report( "/a/q/", "g", efsw::Actions::Add, crossing );
	second.report( "/b/", "f", efsw::Actions::Delete, crossing );
	second.report( "/b/", "m", efsw::Actions::Add, left );
	runPass( batch, watches );

	int leaving = 0;
	for ( const auto& event : listener.getEvents() )
		if ( efsw::Actions::Delete == std::get<0>( event ) && std::get<1>( event ) == "m" )
			leaving++;
	EXPECT_EQ( 1, leaving );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "m" ) );
}

// A file moved into a subdirectory, and another one added at its old path, all in one watch's
// pass: delivered as a move at its destination, it would follow the new file's Add, and name
// the new file's path as its source. Its halves are reported instead, in their order.
UTEST( FileActionBatch, MoveWhoseSourcePathIsTakenFirstIsNotPaired ) {
	START_BATCH_TEST();
	efsw::FileInfo moved = file.make( "moved" );
	efsw::FileInfo added = file.make( "added" );
	second.report( "/w/", "g", efsw::Actions::Delete, moved );
	second.report( "/w/", "g", efsw::Actions::Add, added );
	second.report( "/w/d/", "g", efsw::Actions::Add, moved );
	runPass( batch, watches );

	expectEvents( listener,
				  { { efsw::Actions::Delete, "g" },
					{ efsw::Actions::Add, "g" },
					{ efsw::Actions::Add, "g" } },
				  utest_result );
}

// A directory arrived twice in one pass, in two watches, after it left a third one, so its
// halves are not paired; a file inside it left for an unwatched directory. The third watch is
// held from the file's Delete, which has no Add; its directory's Delete, before it, is held too:
// on the next pass the file comes back to a watch, and its move from inside the directory comes
// before the listener is told the directory is gone.
UTEST( FileActionBatch, HoldInsideADeletedDirectoryHoldsTheDirectory ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "d", true );
	efsw::FileInfo inner = file.make( "d/f" );
	first.report( "/w1/", "n1", efsw::Actions::Add, directory );
	second.report( "/w2/", "n8", efsw::Actions::Add, directory );
	third.report( "/w3/", "d", efsw::Actions::Delete, directory );
	third.report( "/w3/d/", "f", efsw::Actions::Delete, inner );
	runPass( batch, watches );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "d" ) );

	second.report( "/w2/", "n12", efsw::Actions::Add, inner );
	runPass( batch, watches );
	runPass( batch, watches );

	const int moved = listener.indexOf( efsw::Actions::Moved, "n12" );
	const int deleted = listener.indexOf( efsw::Actions::Delete, "d" );
	EXPECT_NE( -1, moved );
	EXPECT_NE( -1, deleted );
	EXPECT_LT( moved, deleted );
}

// A directory renamed in its watch while another directory moved into it from another watch,
// both compared with their trees, and the inner one reported, as the polling backends report
// directories, with a final separator. The inner move enters the outer tree: what it holds is
// reported by its own comparison, once, not again by the outer one.
UTEST( FileActionBatch, DirectoryMovedIntoAMovedTreeIsReportedOnce ) {
	START_BATCH_TEST();
	efsw::FileInfo outer = file.make( "outer", true );
	efsw::FileInfo kept = file.make( "outer/kept" );
	efsw::FileInfo inner = file.make( "inner", true );
	efsw::FileInfo carried = file.make( "inner/carried" );
	efsw::FileInfo joined = file.make( "joined" );
	std::vector<efsw::FileInfoList> outerBefore( 1 ), innerBefore( 1 );
	outerBefore[0].push_back( at( kept, "/b/d/kept" ) );
	innerBefore[0].push_back( at( carried, "/a/d/carried" ) );
	first.report( "/a/", "d", efsw::Actions::Delete, inner );
	first.GiveUp.emplace_back( at( inner, "/a/d" ), std::move( innerBefore ) );
	second.report( "/b/", "n4", efsw::Actions::Add, outer );
	second.report( "/b/n4/", "d", efsw::Actions::Add, inner );
	second.Next.back().Info.Filepath += efsw::FileSystem::getOSSlash();
	second.report( "/b/", "d", efsw::Actions::Delete, outer );
	second.GiveUp.emplace_back( at( outer, "/b/d" ), std::move( outerBefore ) );
	second.Tree = { at( kept, "/b/n4/kept" ), at( inner, "/b/n4/d" ),
					at( carried, "/b/n4/d/carried" ), at( joined, "/b/n4/d/joined" ) };
	runPass( batch, { &second, &first, &third } );

	auto events = listener.getEvents();
	int joinedAdds = 0;
	for ( const auto& event : events ) {
		EXPECT_TRUE( std::get<1>( event ) != "kept" );
		EXPECT_TRUE( std::get<1>( event ) != "carried" );
		if ( efsw::Actions::Add == std::get<0>( event ) && std::get<1>( event ) == "joined" )
			joinedAdds++;
	}
	EXPECT_EQ( 1, joinedAdds );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "n4" ) );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "d" ) );
}

// kqueue may install a newly arrived tree, then scan it again in the same pass after an
// entry disappeared. The comparison already reports that Delete; the destination's scan
// must not deliver it again after the compared move.
UTEST( FileActionBatch, DestinationDeletesAfterArrivalBelongToTheComparedTree ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo gone = file.make( "outer/gone" );
	tree.was( gone, "gone" );
	tree.move( first, second );
	second.report( "/dst/outer/", "gone", efsw::Actions::Delete, gone );
	runPass( batch, watches );
	runPass( batch, watches );
	auto events = listener.getEvents();
	ASSERT_EQ( 2u, events.size() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Delete, "gone" ) );
}

UTEST( FileActionBatch, ArrivalRescanChangesReplayOnlyOnce ) {
	MovedFile file;
	ASSERT_TRUE( file.create() );
	efsw::FileActionBatch batch;
	PathListener listener;
	FakeWatch source( 1, batch, &listener ), destination( 2, batch, &listener );
	MovedTree tree( file );
	const efsw::FileInfo inner = file.make( "outer/inner", true );
	const efsw::FileInfo other = file.make( "outer/other", true );
	const efsw::FileInfo leaf = file.make( "outer/inner/file" );
	const efsw::FileInfo g = file.make( "outer/other/g" );
	const efsw::FileInfo a = file.make( "outer/a" );
	const efsw::FileInfo b = file.make( "outer/b" );
	const efsw::FileInfo deeper = file.make( "outer/deeper", true );
	const std::vector<std::pair<std::string, efsw::FileInfo>> before{
		{ "inner", inner }, { "inner/file", leaf }, { "other", other },
		{ "other/g", g }, { "a", a }, { "b", b } };
	const std::vector<std::pair<std::string, efsw::FileInfo>> after{
		{ "renamed", inner }, { "renamed/file", leaf }, { "renamed/deeper", deeper },
		{ "renamed/deeper/a", a }, { "g", g }, { "b", b } };
	ReplayTree model;
	model.Entries[slashes( "/src" )] = id( 10001 );
	model.Entries[slashes( "/dst" )] = id( 10002 );
	model.Entries[slashes( "/src/outer" )] = tree.Outer.identity();
	for ( const auto& entry : before ) {
		tree.was( entry.second, entry.first );
		model.Entries[slashes( "/src/outer/" + entry.first )] = entry.second.identity();
	}
	for ( const auto& entry : after )
		tree.is( destination, entry.second, entry.first );
	tree.move( source, destination );
	// The destination first installed the arriving tree's old layout, then rescan() found
	// the changes. These records are not deletions of a previous destination occupant.
	destination.report( "/dst/outer/", "inner", efsw::Actions::Add, inner );
	destination.report( "/dst/outer/", "other", efsw::Actions::Add, other );
	destination.report( "/dst/outer/", "g", efsw::Actions::Add, g );
	destination.report( "/dst/outer/", "a", efsw::Actions::Delete, a );
	destination.report( "/dst/outer/", "renamed", efsw::Actions::Add, inner );
	destination.report( "/dst/outer/renamed/", "deeper", efsw::Actions::Add, deeper );
	destination.report( "/dst/outer/", "inner", efsw::Actions::Delete, inner );
	destination.report( "/dst/outer/", "other", efsw::Actions::Delete, other );
	runPass( batch, { &source, &destination } );
	runPass( batch, { &source, &destination } );
	for ( const auto& event : listener.Events ) {
		PathListener::Recorded normalized = event;
		normalized.Path = slashes( normalized.Path );
		normalized.OldPath = slashes( normalized.OldPath );
		const std::string problem = model.apply( normalized );
		EXPECT_TRUE( problem.empty() );
		if ( !problem.empty() )
			printf( "%s\n", problem.c_str() );
	}
	ASSERT_EQ( 6u, listener.Events.size() );
	std::set<std::string> expected{ slashes( "/src" ), slashes( "/dst" ),
								  slashes( "/dst/outer" ) };
	for ( const auto& entry : after )
		expected.insert( slashes( "/dst/outer/" + entry.first ) );
	std::set<std::string> actual;
	for ( const auto& entry : model.Entries )
		actual.insert( entry.first );
	EXPECT_TRUE( expected == actual );
}

// Seed 46, without filesystem timing: an arriving tree is scanned before its file leaves,
// while the source sees both moves. A refresh collects that cached file's Delete in this
// pass; otherwise the next pass reports the comparison's Delete a second time.
UTEST( FileActionBatch, DepartureFromAnArrivingTreeRefreshesItsSnapshot ) {
	struct ArrivingWatch : FakeWatch {
		using FakeWatch::FakeWatch;

		void watch() override {
			if ( Scans == 1 ) {
				for ( const auto& entry : Tree )
					report( "/dst/outer/", "file", efsw::Actions::Delete, entry );
				Tree.clear();
				Snapshot.clear();
			}
			FakeWatch::watch();
		}
	};
	efsw::FileActionBatch batch;
	PathListener listener;
	ArrivingWatch destination( 1, batch, &listener );
	FakeWatch source( 2, batch, &listener );
	FakeWatch unrelated( 3, batch, &listener );
	const auto outer = synthetic( "", id( 1001 ), true );
	const auto file = synthetic( "", id( 1002 ), false );
	destination.Tree = { at( file, "/dst/outer/file" ) };
	destination.Snapshot.insert( file.identity() );
	destination.report( "/dst/", "outer", efsw::Actions::Add, outer );
	source.report( "/src/", "file", efsw::Actions::Add, file );
	source.report( "/src/", "outer", efsw::Actions::Delete, outer );
	source.report( "/src/outer/", "file", efsw::Actions::Delete, file );
	source.GiveUp.emplace_back( outer, std::vector<efsw::FileInfoList>() );
	ReplayTree model;
	model.Entries[slashes( "/src" )] = id( 10 );
	model.Entries[slashes( "/dst" )] = id( 11 );
	model.Entries[slashes( "/src/outer" )] = outer.identity();
	model.Entries[slashes( "/src/outer/file" )] = file.identity();
	runPass( batch, { &destination, &source, &unrelated } );
	EXPECT_EQ( 2, destination.Scans );
	EXPECT_EQ( 1, source.Scans );
	EXPECT_EQ( 1, unrelated.Scans );
	runPass( batch, { &destination, &source, &unrelated } );
	for ( const auto& event : listener.Events ) {
		auto normalized = event;
		normalized.Path = slashes( normalized.Path );
		normalized.OldPath = slashes( normalized.OldPath );
		const std::string problem = model.apply( normalized );
		EXPECT_STREQ( "", problem.c_str() );
	}
	EXPECT_EQ( 3u, listener.Events.size() );
	EXPECT_EQ( 4u, model.Entries.size() );
	EXPECT_EQ( 1u, model.Entries.count( slashes( "/src/file" ) ) );
	EXPECT_EQ( 0u, model.Entries.count( slashes( "/dst/outer/file" ) ) );
}

// A departure already absent from the destination's snapshot, and an unrelated Add, need
// no refresh. Neither ordinary Adds nor tree comparison alone should introduce rescans.
UTEST( FileActionBatch, DeparturesAlreadyAbsentFromAnArrivingTreeDoNotRescan ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	const auto kept = file.make( "outer/kept" );
	const auto left = file.make( "outer/left" );
	const auto unrelated = file.make( "unrelated" );
	tree.was( kept, "kept" );
	tree.was( left, "left" );
	tree.is( second, kept, "kept" );
	second.Snapshot.insert( kept.identity() );
	tree.move( first, second );
	third.report( "/other/", "left", efsw::Actions::Add, left );
	third.report( "/other/", "unrelated", efsw::Actions::Add, unrelated );
	runPass( batch, watches );
	EXPECT_EQ( 1, first.Scans );
	EXPECT_EQ( 1, second.Scans );
	EXPECT_EQ( 1, third.Scans );
	EXPECT_EQ( 4u, listener.getEventCount() );
}

// A rename collected with the arrival, not on a later scan: holding the whole move must
// retain that distinction, so releasing it does not deliver both its comparison and rename.
UTEST( FileActionBatch, ArrivalRenameStaysWithItsHeldTree ) {
	START_BATCH_TEST();
	MovedTree tree( file );
	efsw::FileInfo renamed = file.make( "outer/a" );
	efsw::FileInfo unrelated = file.make( "unrelated" );
	tree.was( renamed, "a" );
	tree.is( second, renamed, "b" );
	second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	tree.move( first, second );
	second.report( "/dst/outer/", "b", efsw::Actions::Moved, renamed );
	second.Next.back().Old = "a";
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );
	runPass( batch, watches );
	const auto events = listener.getEvents();
	ASSERT_EQ( 3u, events.size() );
	EXPECT_EQ( 0, listener.indexOf( efsw::Actions::Delete, "unrelated" ) );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Moved, "b" ) );
}

// Renaming an ancestor and then the arriving directory itself must not lose the arrival's
// comparison. Repeated root renames rebase the tree once, not once per entry per rename.
UTEST( FileActionBatch, HeldArrivalFollowsRenamedAncestors ) {
	START_BATCH_TEST();
	const auto outer = file.make( "outer", true );
	const auto parent = file.make( "parent", true );
	const auto leaf = file.make( "leaf" );
	const auto added = file.make( "new" );
	const auto unrelated = file.make( "unrelated" );
	first.report( "/src/", "outer", efsw::Actions::Delete, outer );
	first.GiveUp.emplace_back( at( outer, "/src/outer" ),
							   std::vector<efsw::FileInfoList>{ { at( leaf, "/src/outer/f" ) } } );
	second.Tree = { at( leaf, "/dst/parent/outer/g" ), at( added, "/dst/parent/outer/new" ) };
	second.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	second.report( "/dst/parent/", "outer", efsw::Actions::Add, outer );
	runPass( batch, watches );
	EXPECT_EQ( 0u, listener.getEventCount() );

	second.MissingTrees.insert( slashes( "/dst/parent/outer" ) );
	second.Tree = { at( leaf, "/dst/next/renamed/h" ), at( added, "/dst/next/renamed/new" ) };
	second.report( "/dst/", "next", efsw::Actions::Moved, parent );
	second.Next.back().Old = "parent";
	second.report( "/dst/next/", "renamed", efsw::Actions::Moved, outer );
	second.Next.back().Old = "outer";
	second.report( "/dst/next/renamed/", "h", efsw::Actions::Moved, leaf );
	second.Next.back().Old = "g";
	runPass( batch, watches );
	runPass( batch, watches );
	const auto events = listener.getEvents();
	ASSERT_EQ( 7u, events.size() );
	EXPECT_EQ( 1, listener.indexOf( efsw::Actions::Moved, "outer" ) );
	EXPECT_EQ( 2, listener.indexOf( efsw::Actions::Moved, "g" ) );
	EXPECT_EQ( 3, listener.indexOf( efsw::Actions::Add, "new" ) );
	EXPECT_EQ( 4, listener.indexOf( efsw::Actions::Moved, "next" ) );
	EXPECT_EQ( 5, listener.indexOf( efsw::Actions::Moved, "renamed" ) );
	EXPECT_EQ( 6, listener.indexOf( efsw::Actions::Moved, "h" ) );
}

// A directory is deleted, then the file inside it, as the generic backend reports them, while
// a new directory arrived in the same tree; then the tree moves to another watch. The earlier
// source events are replayed before the moved tree is compared. Replaying the file's Delete
// must not bring back the deleted directory, which the comparison then reported deleted again,
// at the new path, after the tree's Moved event.
UTEST( FileActionBatch, DeleteInsideADeletedDirectoryBeforeItsTreeMovesIsReportedOnce ) {
	START_BATCH_TEST();
	efsw::FileInfo tree = file.make( "tree", true );
	efsw::FileInfo arrived = file.make( "tree/arrived", true );
	efsw::FileInfo gone = file.make( "tree/gone", true );
	efsw::FileInfo inner = file.make( "tree/gone/inner" );
	std::vector<efsw::FileInfoList> before( 1 );
	before[0] = { at( arrived, "/src/p/arrived" ) };
	first.report( "/src/p/", "arrived", efsw::Actions::Add, arrived );
	first.report( "/src/p/", "gone", efsw::Actions::Delete, gone );
	first.report( "/src/p/gone/", "inner", efsw::Actions::Delete, inner );
	first.report( "/src/", "p", efsw::Actions::Delete, tree );
	first.GiveUp.emplace_back( at( tree, "/src/p" ), std::move( before ) );
	second.Tree = { at( arrived, "/dst/p/arrived" ) };
	second.report( "/dst/", "p", efsw::Actions::Add, tree );
	runPass( batch, watches );

	int deletes = 0;
	int movedAt = -1;
	auto events = listener.getEvents();
	for ( size_t i = 0; i < events.size(); i++ ) {
		if ( efsw::Actions::Moved == std::get<0>( events[i] ) && std::get<1>( events[i] ) == "p" )
			movedAt = static_cast<int>( i );
		if ( efsw::Actions::Delete == std::get<0>( events[i] ) &&
			 std::get<1>( events[i] ) == "gone" ) {
			deletes++;
			EXPECT_TRUE( movedAt < 0 );
		}
	}
	EXPECT_NE( -1, movedAt );
	EXPECT_EQ( 1, deletes );
}

// A directory gets new entries, then moves to a watch scanned before its source's watch. The
// move is delivered at its destination, earlier in the pass than the source's Adds, which
// happened before the directory left: they must still come first, at the paths they had.
UTEST( FileActionBatch, SourceAddsBeforeAMoveToAnEarlierWatchComeFirst ) {
	START_BATCH_TEST();
	efsw::FileInfo parent = file.make( "parent", true );
	efsw::FileInfo moved = file.make( "parent/d", true );
	efsw::FileInfo inner = file.make( "parent/d/n9", true );
	efsw::FileInfo added = file.make( "parent/d/n35" );
	efsw::FileInfo nested = file.make( "parent/d/n9/n37" );
	std::vector<efsw::FileInfoList> before( 1 );
	before[0] = { at( inner, "/b/d/n9" ) };
	first.report( "/a/", "n27", efsw::Actions::Add, parent );
	first.report( "/a/n27/", "d", efsw::Actions::Add, moved );
	first.Tree = { at( inner, "/a/n27/d/n9" ), at( added, "/a/n27/d/n35" ),
				   at( nested, "/a/n27/d/n9/n37" ) };
	second.report( "/b/d/", "n35", efsw::Actions::Add, added );
	second.report( "/b/d/n9/", "n37", efsw::Actions::Add, nested );
	second.report( "/b/", "d", efsw::Actions::Delete, moved );
	second.GiveUp.emplace_back( at( moved, "/b/d" ), std::move( before ) );
	runPass( batch, watches );

	const int move = listener.indexOf( efsw::Actions::Moved, "d" );
	EXPECT_NE( -1, move );
	int adds = 0;
	auto events = listener.getEvents();
	for ( size_t i = 0; i < events.size(); i++ ) {
		const std::string& name = std::get<1>( events[i] );
		if ( efsw::Actions::Add == std::get<0>( events[i] ) && ( name == "n35" || name == "n37" ) ) {
			adds++;
			EXPECT_LT( static_cast<int>( i ), move );
		}
	}
	EXPECT_EQ( 2, adds );
}

// A directory renamed in its watch, with a file created in it after the watch last listed it,
// is held to the next pass by an unpaired Delete; there, the file moves to another watch. The
// held rename is compared with the tree it arrived with, which had the file, and leaves it to
// its own move; but the listener was never told the file existed in the directory. Its move is
// an Add where it went.
UTEST( FileActionBatch, EntryLeavingAHeldComparedTreeUnknownToItsSourceIsAnAdd ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "directory", true );
	efsw::FileInfo created = file.make( "directory/new" );
	efsw::FileInfo gone = file.make( "gone" );
	second.report( "/w/", "gone", efsw::Actions::Delete, gone );
	second.report( "/w/", "a", efsw::Actions::Delete, directory );
	second.GiveUp.emplace_back( at( directory, "/w/a" ), std::vector<efsw::FileInfoList>( 1 ) );
	second.report( "/w/", "b", efsw::Actions::Add, directory );
	second.Tree = { at( created, "/w/b/new" ) };
	runPass( batch, watches );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Moved, "b" ) );

	second.Tree.clear();
	second.report( "/w/b/", "new", efsw::Actions::Delete, created );
	first.report( "/v/", "new", efsw::Actions::Add, created );
	runPass( batch, watches );

	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "b" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Moved, "new" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "new" ) );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "new" ) );
}

// A directory moves out of its parent directory, then the parent moves to a registration
// scanned first, which does not watch inside it, as a non-recursive root. Delivered first, the
// parent's move takes the directory with it for the listener: the directory's own move must
// not then name its source inside the parent. Both orders of the two destinations' paths:
// whether the child's move is inside the parent's source does not depend on them.
void runMoveOutOfADirectoryMovedFirst( const std::string& parentName, MovedFile& file,
									   int* utest_result ) {
	efsw::FileActionBatch batch;
	TestListener listener;
	FakeWatch first( 1, batch, &listener );
	FakeWatch second( 2, batch, &listener );
	efsw::FileInfo parent = file.make( "parent" + parentName, true );
	efsw::FileInfo child = file.make( "parent" + parentName + "/child", true );
	std::vector<efsw::FileInfoList> before( 1 );
	before[0] = { at( child, "/r/w1/n44/n92" ) };
	first.WatchesTrees = false;
	first.report( "/r/", parentName, efsw::Actions::Add, parent );
	second.report( "/r/w1/", "n92", efsw::Actions::Add, child );
	second.report( "/r/w1/n44/", "n92", efsw::Actions::Delete, child );
	second.report( "/r/w1/", "n44", efsw::Actions::Delete, parent );
	second.GiveUp.emplace_back( at( parent, "/r/w1/n44" ), std::move( before ) );
	runPass( batch, { &first, &second } );

	const int parentMove = listener.indexOf( efsw::Actions::Moved, parentName );
	const int childMove = listener.indexOf( efsw::Actions::Moved, "n92" );
	EXPECT_NE( -1, parentMove );
	// Either the child's move comes first, from inside the parent, or it is an Add after it.
	if ( childMove != -1 )
		EXPECT_LT( childMove, parentMove );
	else
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "n92" ) );
}

UTEST( FileActionBatch, MoveOutOfADirectoryMovedFirstToAnUnwatchedTree ) {
	START_BATCH_TEST();
	(void)watches;
	runMoveOutOfADirectoryMovedFirst( "a44", file, utest_result );
	runMoveOutOfADirectoryMovedFirst( "z44", file, utest_result );
}

// A directory moves into a watch, which scans it with a file that moved in meanwhile, then finds
// it gone again in the same pass: it left for a third watch. The directory's first move is still
// compared, with the tree its destination saw, from the Deletes it then reported: the listener
// is told of the file, and the next move carries it.
UTEST( FileActionBatch, MoveIntoAWatchThatLosesTheDirectoryInThePassIsCompared ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "directory", true );
	efsw::FileInfo arrived = file.make( "directory/n123" );
	efsw::FileInfo gone = file.make( "gone" );
	// first is w1, the first destination; second is w2, the source; third is w0, scanned first.
	first.WatchesTrees = false;
	first.report( "/w1/", "n125", efsw::Actions::Add, directory );
	first.report( "/w1/d/", "n81", efsw::Actions::Delete, gone );
	first.report( "/w1/", "n125", efsw::Actions::Delete, directory );
	first.report( "/w1/n125/", "n123", efsw::Actions::Delete, arrived );
	second.report( "/w2/", "n0", efsw::Actions::Delete, directory );
	second.GiveUp.emplace_back( at( directory, "/w2/n0" ), std::vector<efsw::FileInfoList>( 1 ) );
	runPass( batch, { &third, &first, &second } );

	third.report( "/w0/", "n125", efsw::Actions::Add, directory );
	third.Tree = { at( arrived, "/w0/n125/n123" ) };
	runPass( batch, { &third, &first, &second } );
	runPass( batch, { &third, &first, &second } );

	int added = 0;
	int moved = 0;
	for ( const auto& event : listener.getEvents() ) {
		if ( efsw::Actions::Add == std::get<0>( event ) && std::get<1>( event ) == "n123" )
			added++;
		if ( efsw::Actions::Moved == std::get<0>( event ) && std::get<1>( event ) == "n125" )
			moved++;
	}
	EXPECT_EQ( 1, added );
	EXPECT_EQ( 2, moved );
}

// A directory leaves a watch, held for a pass: its destination is not scanned yet. On the next
// pass another watch is found with it, scanned with the directory's entry, and a file that left
// the directory moves to a watch held for a Delete of its own: the file's Delete, released, is
// held again with that move. The pass's released events then end before the arrival, which is
// new: its comparison must not undo the entry its scan found, and report it deleted.
UTEST( FileActionBatch, ArrivalAfterAReleasedSourceHeldAgainKeepsItsEntries ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "n63", true );
	efsw::FileInfo entry = file.make( "n63/n38", true );
	efsw::FileInfo leaving = file.make( "n63/f" );
	efsw::FileInfo gone = file.make( "gone" );
	// first is w0, the directory's destination; second is w3, its source; third is w2, where
	// the file goes.
	second.report( "/w3/", "n63", efsw::Actions::Delete, directory );
	second.report( "/w3/n63/", "n38", efsw::Actions::Delete, entry );
	second.report( "/w3/n63/", "f", efsw::Actions::Delete, leaving );
	std::vector<efsw::FileInfoList> before( 1 );
	before[0] = { at( entry, "/w3/n63/n38" ), at( leaving, "/w3/n63/f" ) };
	second.GiveUp.emplace_back( at( directory, "/w3/n63" ), std::move( before ) );
	runPass( batch, watches );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "n63" ) );

	first.report( "/w0/n46/", "n63", efsw::Actions::Add, directory );
	first.report( "/w0/n46/n63/", "n38", efsw::Actions::Add, entry );
	first.Tree = { at( entry, "/w0/n46/n63/n38" ) };
	third.report( "/w2/", "gone", efsw::Actions::Delete, gone );
	third.report( "/w2/n59/", "f", efsw::Actions::Add, leaving );
	runPass( batch, watches );
	runPass( batch, watches );

	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "n63" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "n38" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Add, "n38" ) );
}

// A directory moves to a non-recursive root, a directory inside it moves to another watch, and
// a file inside that one to a third. The middle move is an Add: the root does not report what
// is inside the outer directory. The file's move must not then name its source at the outer
// directory's old path, which the listener was told it left: the next enclosing move, the outer
// one, is where the listener knows it, and from a root that does not watch inside, an Add.
UTEST( FileActionBatch, MoveInsideAMoveReportedAsAnAddFollowsTheNextEnclosingMove ) {
	START_BATCH_TEST();
	FakeWatch fourth( 4, batch, &listener );
	watches.push_back( &fourth );
	efsw::FileInfo outer = file.make( "n104", true );
	efsw::FileInfo middle = file.make( "n104/n110", true );
	efsw::FileInfo leaf = file.make( "n104/n110/n83" );
	first.WatchesTrees = false;
	first.report( "/r/", "n112", efsw::Actions::Add, outer );
	second.report( "/r/w1/", "n104", efsw::Actions::Delete, outer );
	second.report( "/r/w1/n104/", "n110", efsw::Actions::Delete, middle );
	second.report( "/r/w1/n104/n110/", "n83", efsw::Actions::Delete, leaf );
	std::vector<efsw::FileInfoList> before( 1 );
	before[0] = { at( middle, "/r/w1/n104/n110" ), at( leaf, "/r/w1/n104/n110/n83" ) };
	second.GiveUp.emplace_back( at( outer, "/r/w1/n104" ), std::move( before ) );
	third.report( "/r/w0/n48/", "n110", efsw::Actions::Add, middle );
	third.Tree = { at( middle, "/r/w0/n48/n110" ) };
	fourth.report( "/r/w2/n101/", "n114", efsw::Actions::Add, leaf );
	runPass( batch, watches );

	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "n112" ) );
	for ( const auto& event : listener.getEvents() )
		if ( std::get<1>( event ) == "n114" && std::get<0>( event ) == efsw::Actions::Moved )
			EXPECT_EQ( std::string::npos, std::get<2>( event ).find( "n104" ) );
	EXPECT_TRUE( listener.indexOf( efsw::Actions::Moved, "n114" ) != -1 ||
				 listener.indexOf( efsw::Actions::Add, "n114" ) != -1 );
}

// A directory moves into a watch, which scans it with its file, and the file moves on to another
// watch in the same pass. The destination watch has not seen the file leave: it reports its
// Delete on its next scan. The listener must be told the file is gone once, not by the moved
// tree's comparison too.
UTEST( FileActionBatch, EntryLeavingAMovedTreeItsDestinationStillHasIsDeletedOnce ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "n26", true );
	efsw::FileInfo leaving = file.make( "n26/n86" );
	// first is w2, the directory's destination; second is w3, its source; third is w0, where
	// the file goes.
	first.report( "/w2/", "n26", efsw::Actions::Add, directory );
	first.Tree = { at( leaving, "/w2/n26/n86" ) };
	second.report( "/w3/n81/", "n26", efsw::Actions::Delete, directory );
	second.report( "/w3/n81/n26/", "n86", efsw::Actions::Delete, leaving );
	std::vector<efsw::FileInfoList> before( 1 );
	before[0] = { at( leaving, "/w3/n81/n26/n86" ) };
	second.GiveUp.emplace_back( at( directory, "/w3/n81/n26" ), std::move( before ) );
	third.report( "/w0/n96/", "n86", efsw::Actions::Add, leaving );
	runPass( batch, watches );

	first.Tree.clear();
	first.report( "/w2/n26/", "n86", efsw::Actions::Delete, leaving );
	runPass( batch, watches );

	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "n26" ) );
	int deletes = 0;
	for ( const auto& event : listener.getEvents() )
		if ( std::get<1>( event ) == "n86" && std::get<0>( event ) == efsw::Actions::Delete )
			deletes++;
	EXPECT_EQ( 1, deletes );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "n86" ) );
}

// The same with a directory: its contents are compared where they are too, and go with its
// Add where it went.
UTEST( FileActionBatch, DirectoryLeavingAMovedTreeItsDestinationStillHasIsDeletedOnce ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "n26", true );
	efsw::FileInfo leaving = file.make( "n26/n86", true );
	efsw::FileInfo inner = file.make( "n26/n86/c" );
	first.report( "/w2/", "n26", efsw::Actions::Add, directory );
	first.Tree = { at( leaving, "/w2/n26/n86" ), at( inner, "/w2/n26/n86/c" ) };
	second.report( "/w3/n81/", "n26", efsw::Actions::Delete, directory );
	second.report( "/w3/n81/n26/", "n86", efsw::Actions::Delete, leaving );
	second.report( "/w3/n81/n26/n86/", "c", efsw::Actions::Delete, inner );
	std::vector<efsw::FileInfoList> before( 1 );
	before[0] = { at( leaving, "/w3/n81/n26/n86" ), at( inner, "/w3/n81/n26/n86/c" ) };
	second.GiveUp.emplace_back( at( directory, "/w3/n81/n26" ), std::move( before ) );
	third.report( "/w0/n96/", "n86", efsw::Actions::Add, leaving );
	third.Tree = { at( inner, "/w0/n96/n86/c" ) };
	runPass( batch, watches );

	first.Tree.clear();
	first.report( "/w2/n26/", "n86", efsw::Actions::Delete, leaving );
	first.report( "/w2/n26/n86/", "c", efsw::Actions::Delete, inner );
	runPass( batch, watches );

	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "n26" ) );
	int deletes = 0, innerDeletes = 0, innerAdds = 0;
	for ( const auto& event : listener.getEvents() ) {
		deletes += std::get<1>( event ) == "n86" && std::get<0>( event ) == efsw::Actions::Delete;
		innerDeletes +=
			std::get<1>( event ) == "c" && std::get<0>( event ) == efsw::Actions::Delete;
		innerAdds += std::get<1>( event ) == "c" && std::get<0>( event ) == efsw::Actions::Add;
	}
	EXPECT_EQ( 1, deletes );
	EXPECT_LE( innerDeletes, 1 );
	EXPECT_LE( innerAdds, 1 );
	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "n86" ) );
}

// A directory moves into a watch, and a directory of that watch moves into it, the move held
// with the watch by an unrelated Delete before it. The arrival's comparison reports the held
// move's destination as created with the tree: the move that remains is its source's Delete,
// delivered on the next pass, not dropped with its superseded destination.
UTEST( FileActionBatch, HeldMoveIntoAComparedTreeKeepsItsSourceDelete ) {
	START_BATCH_TEST();
	efsw::FileInfo arrived = file.make( "n169", true );
	efsw::FileInfo renamed = file.make( "n80", true );
	efsw::FileInfo gone = file.make( "n76", true );
	// first is w2, the arrival's source; second is w3, its destination.
	first.report( "/w2/", "n93", efsw::Actions::Delete, arrived );
	first.GiveUp.emplace_back( at( arrived, "/w2/n93" ), std::vector<efsw::FileInfoList>( 1 ) );
	second.report( "/w3/", "n169", efsw::Actions::Add, arrived );
	second.report( "/w3/d/", "n76", efsw::Actions::Delete, gone );
	second.report( "/w3/d/n51/", "n80", efsw::Actions::Delete, renamed );
	second.report( "/w3/n169/", "n176", efsw::Actions::Add, renamed );
	second.Tree = { at( renamed, "/w3/n169/n176" ) };
	runPass( batch, watches );
	runPass( batch, watches );
	runPass( batch, watches );

	EXPECT_NE( -1, listener.indexOf( efsw::Actions::Moved, "n169" ) );
	// The listener had n80: either it moved to n176, or it is deleted and n176 added.
	const bool moved = -1 != listener.indexOf( efsw::Actions::Moved, "n176" );
	EXPECT_TRUE( moved || -1 != listener.indexOf( efsw::Actions::Delete, "n80" ) );
	EXPECT_TRUE( moved || -1 != listener.indexOf( efsw::Actions::Add, "n176" ) );
}

// A file moves out of a directory to another place in the same watch, and the directory is
// deleted: its Delete waits for the move, and the move's destination, reported after it by the
// same watch, must not wait behind it in turn. The move comes first, from where the listener
// knows the file.
UTEST( FileActionBatch, MoveOutOfADeletedDirectoryInOneWatchPrecedesItsDelete ) {
	START_BATCH_TEST();
	(void)watches;
	efsw::FileInfo directory = file.make( "d", true );
	efsw::FileInfo moved = file.make( "d/f" );
	first.report( "/w3/d/", "f", efsw::Actions::Delete, moved );
	first.report( "/w3/", "d", efsw::Actions::Delete, directory );
	first.report( "/w3/n15/", "f", efsw::Actions::Add, moved );
	runPass( batch, { &first } );

	const int deleted = listener.indexOf( efsw::Actions::Delete, "d" );
	const int move = listener.indexOf( efsw::Actions::Moved, "f" );
	EXPECT_NE( -1, deleted );
	if ( move != -1 )
		EXPECT_LT( move, deleted );
	else
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "f" ) );
}

// A directory moves within a tree, and a scan sees it arrive before its old parent's watch,
// whose directory was renamed meanwhile, sees it leave: the source's tree lists it at both
// places. The tree moves to another watch, which sees it once: the listener, told of both, is
// told the stale one is gone.
UTEST( FileActionBatch, MovedTreeListingADirectoryTwiceDeletesTheStaleOne ) {
	const PlainTree before{ { at( { "n24" } ), { id( 2 ), true } },
							{ at( { "n24", "d" } ), { id( 4 ), true } },
							{ at( { "n24", "d", "n48" } ), { id( 5 ), true } },
							{ at( { "n24", "n21" } ), { id( 3 ), true } },
							{ at( { "n24", "n21", "d" } ), { id( 4 ), true } },
							{ at( { "n24", "n21", "d", "n48" } ), { id( 5 ), true } } };
	const PlainTree after{ { at( { "n82" } ), { id( 2 ), true } },
						   { at( { "n82", "d" } ), { id( 4 ), true } },
						   { at( { "n82", "d", "n48" } ), { id( 5 ), true } },
						   { at( { "n82", "n21" } ), { id( 3 ), true } } };
	checkReplay( before, after, utest_result, "directory listed twice" );
}

// A directory arrives in a watch and is renamed to another parent before the watch watches it:
// the listener was told of it, and of what moved in with it, but the watch never saw inside it.
// Its Delete and its Add elsewhere must not pair as a move, which would report the entries the
// new place has as carried with it: the listener is told it left, then of what arrived.
UTEST( FileActionBatch, UntrackedDirectoryIsNotPairedAsAMove ) {
	START_BATCH_TEST();
	(void)watches;
	efsw::FileInfo directory = file.make( "n104", true );
	efsw::FileInfo arrived = file.make( "n104/n5" );
	first.report( "/w0/n33/n30/", "n104", efsw::Actions::Delete, directory );
	first.Next.back().Untracked = true;
	first.report( "/w0/n33/n23/n66/", "n104", efsw::Actions::Add, directory );
	first.report( "/w0/n33/n23/n66/n104/", "n5", efsw::Actions::Add, arrived );
	first.Tree = { at( arrived, "/w0/n33/n23/n66/n104/n5" ) };
	runPass( batch, { &first } );

	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Moved, "n104" ) );
	const int deleted = listener.indexOf( efsw::Actions::Delete, "n104" );
	const int added = listener.indexOf( efsw::Actions::Add, "n104" );
	EXPECT_NE( -1, deleted );
	EXPECT_LT( deleted, added );
	EXPECT_LT( added, listener.indexOf( efsw::Actions::Add, "n5" ) );
}

namespace {

/// Replays the events on a set of paths, as a listener keeping a tree would. Paths are kept with
/// '/' separators: events mix the platform's with those of the scripted directories.
class ReplayListener : public efsw::FileWatchListener {
  public:
	std::set<std::string> Paths;
	/// The moves from a path the replay did not have, and the Adds of one it had.
	std::vector<std::string> Errors;

	/// Without a drive letter, which Windows adds to the scripted absolute paths.
	static std::string normalized( std::string path ) {
		std::replace( path.begin(), path.end(), '\\', '/' );
		if ( path.size() > 2 && path[1] == ':' && path[2] == '/' )
			path.erase( 0, 2 );
		return path;
	}

	void handleFileAction( efsw::WatchID, const std::string& dir, const std::string& filename,
						   efsw::Action action, const std::string& oldFilename ) override {
		const char slash = '/';
		std::string directory( normalized( dir ) );
		if ( !directory.empty() && directory.back() != slash )
			directory += slash;
		const std::string path( directory + filename );
		if ( efsw::Actions::Add == action ) {
			if ( Paths.count( path ) )
				Errors.push_back( "Add of existing " + path );
			Paths.insert( path );
		} else if ( efsw::Actions::Delete == action ) {
			erase( path );
		} else if ( efsw::Actions::Moved == action ) {
			const std::string old( normalized( oldFilename ) );
			const std::string from( !old.empty() && old[0] == slash ? old : directory + old );
			if ( !Paths.count( from ) )
				Errors.push_back( "Moved from missing " + from );
			std::vector<std::string> moved;
			for ( const std::string& known : Paths )
				if ( known == from || 0 == known.compare( 0, from.size() + 1, from + slash ) )
					moved.push_back( path + known.substr( from.size() ) );
			erase( from );
			Paths.insert( path );
			Paths.insert( moved.begin(), moved.end() );
		}
	}

  private:
	void erase( const std::string& path ) {
		const char slash = '/';
		for ( auto it = Paths.begin(); it != Paths.end(); )
			if ( *it == path || 0 == it->compare( 0, path.size() + 1, path + slash ) )
				it = Paths.erase( it );
			else
				++it;
	}
};

/// A fake watch whose second scan, a rescan during the pass, finds other events and a changed
/// tree.
class RescannedWatch : public FakeWatch {
  public:
	std::vector<Pending> RescanNext;
	std::vector<efsw::FileInfo> RescanTree;

	using FakeWatch::FakeWatch;

	void watch() override {
		if ( 1 == Scans ) {
			Next = std::move( RescanNext );
			Tree = std::move( RescanTree );
		}
		FakeWatch::watch();
	}
};

} // namespace

// A directory arrives in a watch, which reports changes inside a subdirectory of it, a file moved
// in from the directory's source watch among them. A rescan of the destination during the pass
// finds the subdirectory gone, so the arriving tree's comparison reports it deleted. That Delete
// must come after the changes inside the subdirectory, which name it.
UTEST( FileActionBatch, ArrivingTreeDeleteWaitsForChangesInsideIt ) {
	START_BATCH_TEST();
	efsw::FileInfo tree = file.make( "n37", true );
	efsw::FileInfo kept = file.make( "n37/n36", true );
	efsw::FileInfo gone = file.make( "n37/n10", true );
	efsw::FileInfo moved = file.make( "f" );
	ReplayListener replay;
	RescannedWatch destination( 4, batch, &replay );
	FakeWatch source( 5, batch, &replay );
	replay.Paths = { "/src/n37", "/src/n37/n36", "/src/n37/n10", "/src/f" };
	destination.Tree = { at( kept, "/dst/n37/n36" ), at( gone, "/dst/n37/n10" ),
						 at( moved, "/dst/n37/n10/f" ) };
	destination.Snapshot = { moved.identity() };
	destination.report( "/dst/", "n37", efsw::Actions::Add, tree );
	destination.report( "/dst/n37/", "n10", efsw::Actions::Modified, gone );
	destination.report( "/dst/n37/n10/", "f", efsw::Actions::Add, moved );
	// The rescan: the subdirectory went away since, and f with it.
	destination.RescanTree = { at( kept, "/dst/n37/n36" ) };
	{
		FakeWatch scratch( 6, batch, NULL );
		scratch.report( "/dst/n37/", "n10", efsw::Actions::Delete, gone );
		destination.RescanNext = scratch.Next;
	}
	std::vector<efsw::FileInfoList> evidence( 1 );
	evidence[0].push_back( at( kept, "/src/n37/n36" ) );
	evidence[0].push_back( at( gone, "/src/n37/n10" ) );
	source.report( "/src/", "f", efsw::Actions::Delete, moved );
	source.report( "/src/", "n37", efsw::Actions::Delete, tree );
	source.GiveUp.emplace_back( at( tree, "/src/n37" ), std::move( evidence ) );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &destination, &source } );
	const std::set<std::string> expected = { "/dst/n37", "/dst/n37/n36" };
	EXPECT_TRUE( expected == replay.Paths );
	// The rescan that found the subdirectory gone ran.
	EXPECT_EQ( 4, destination.Scans );
}

// A directory renamed inside a watch loses an entry before the watch scans it there, then a
// rescan during the pass finds an enclosing directory renamed too. The rename's comparison
// still finds its tree, where the rescan moved it, and reports the entry deleted.
UTEST( FileActionBatch, RenamedTreeRelocatedByARescanStillReportsItsDeletes ) {
	START_BATCH_TEST();
	efsw::FileInfo d = file.make( "d", true );
	efsw::FileInfo n6 = file.make( "d/n6", true );
	efsw::FileInfo renamed = file.make( "d/n6/n21", true );
	efsw::FileInfo gone = file.make( "d/n6/n21/n18", true );
	ReplayListener replay;
	RescannedWatch w1( 1, batch, &replay );
	FakeWatch w2( 2, batch, &replay );
	replay.Paths = { "/w1/d", "/w1/d/n6", "/w1/d/n6/n17", "/w1/d/n6/n17/n18" };
	auto add = [&]( FakeWatch& w, const char* path, efsw::Action action, const efsw::FileInfo& info,
					const std::string& old = "" ) {
		std::string p( path );
		const size_t slash = p.rfind( '/' );
		w.report( p.substr( 0, slash + 1 ), p.substr( slash + 1 ), action, at( info, p ) );
		w.Next.back().Old = old;
	};
	const efsw::Action A = efsw::Actions::Add, D = efsw::Actions::Delete,
					   M = efsw::Actions::Modified;
	add( w1, "/w1/d/n6", M, n6 );
	add( w1, "/w1/d/n6/n21", A, renamed );
	add( w1, "/w1/d/n6/n17", D, renamed );
	add( w1, "/w1/d/n6/n17/n18", D, gone );
	// The generic backend's evidence: its Deletes, of what the directory's watcher listed.
	w1.GiveUp.emplace_back( at( renamed, "/w1/d/n6/n17" ), std::vector<efsw::FileInfoList>() );
	w1.Tree = { at( n6, "/w1/d/n6" ), at( renamed, "/w1/d/n6/n21" ) };
	// The file w2 reports added is in w1's snapshot: w1 is scanned again, and finds d renamed.
	w1.Snapshot = { file.Identity };
	add( w2, "/w2/file.txt", A, file.Info );
	{
		FakeWatch scratch( 9, batch, NULL );
		add( scratch, "/w1/n24", efsw::Actions::Moved, d, "d" );
		w1.RescanNext = scratch.Next;
	}
	w1.RescanTree = { at( n6, "/w1/n24/n6" ), at( renamed, "/w1/n24/n6/n21" ) };
	// Nothing is watched at the old paths since.
	w1.MissingTrees = { slashes( "/w1/d" ), slashes( "/w1/d/" ), slashes( "/w1/d/n6/n21" ),
						slashes( "/w1/d/n6/n21/" ) };
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &w1, &w2 } );
	// The rescan that found d renamed ran.
	EXPECT_EQ( 4, w1.Scans );
	EXPECT_TRUE( replay.Errors.empty() );
	const std::set<std::string> expected = { "/w1/n24", "/w1/n24/n6", "/w1/n24/n6/n21",
											 "/w2/file.txt" };
	EXPECT_TRUE( expected == replay.Paths );
}

// A watch's events are held to the next pass: a directory rename, then a Delete inside it at its
// new name, which pairs with an earlier Add. The move is delivered at the Add, before the rename:
// it names its source as it was then.
UTEST( FileActionBatch, HeldMoveBeforeARenameOfItsSourceNamesItsSourceBeforeTheRename ) {
	START_BATCH_TEST();
	const auto directory = file.make( "n159", true );
	const auto unrelated = file.make( "unrelated" );
	ReplayListener replay;
	FakeWatch source( 4, batch, &replay );
	FakeWatch held( 5, batch, &replay );
	replay.Paths = { "/dst/unrelated", "/dst/a", "/dst/a/n159", "/dst/a/n159/file.txt" };
	// Waits a pass, with the later events of its watch: it was scanned after another watch.
	held.report( "/dst/", "unrelated", efsw::Actions::Delete, unrelated );
	held.report( "/dst/", "file.txt", efsw::Actions::Add, file.Info );
	held.report( "/dst/a/", "n187", efsw::Actions::Moved, directory );
	held.Next.back().Old = "n159";
	held.report( "/dst/a/n187/", "file.txt", efsw::Actions::Delete, file.Info );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &source, &held } );
	EXPECT_TRUE( replay.Errors.empty() );
	const std::set<std::string> expected = { "/dst/file.txt", "/dst/a", "/dst/a/n187" };
	EXPECT_TRUE( expected == replay.Paths );
}

// A directory moves from a watch to another, after a subdirectory of it moved there on its own,
// and an entry of the subdirectory moved on from there to a third place in that watch. The
// source watch reports the whole tree deleted, the destination finds each where it is now. The
// tree's changes report the subdirectory deleted from it, then added where it went: the entry,
// which the listener never saw inside it, is an Add too.
UTEST( FileActionBatch, EntryLeavingASubdirectoryThatLeftAMovedTreeIsAnAdd ) {
	START_BATCH_TEST();
	auto dir = [&]( const char* name ) { return file.make( name, true ); };
	auto f = [&]( const char* name ) { return file.make( name ); };
	const efsw::FileInfo n69 = dir( "n69" ), n27 = dir( "n27" ), d = dir( "d" ), n21 = dir( "n21" ),
				   n75 = dir( "n75" ), n2 = dir( "n2" ), n44 = dir( "n44" );
	const efsw::FileInfo n104 = f( "n104" ), n80 = f( "n80" ), n64 = f( "n64" ), n49 = f( "n49" ),
				   n92 = f( "n92" ), n67 = f( "n67" );
	ReplayListener replay;
	FakeWatch w0( 4, batch, &replay );
	FakeWatch w1( 1, batch, &replay );
	FakeWatch w2( 2, batch, &replay );
	FakeWatch w3( 3, batch, &replay );
	replay.Paths = { "/w3/n69", "/w3/n69/n104", "/w3/n69/n27", "/w3/n69/n27/n80", "/w1/d",
					 "/w1/n21", "/w1/n21/n49", "/w1/n21/n75", "/w1/n21/n75/n64", "/w1/n21/n2",
					 "/w1/n21/n2/n44", "/w1/n21/n2/n44/n92", "/w1/n21/n2/n44/n67" };
	auto add = [&]( FakeWatch& w, const char* path, efsw::Action action, const efsw::FileInfo& info ) {
		std::string p( path );
		const size_t slash = p.rfind( '/' );
		w.report( p.substr( 0, slash + 1 ), p.substr( slash + 1 ), action, at( info, p ) );
	};
	const efsw::Action A = efsw::Actions::Add, D = efsw::Actions::Delete,
					   M = efsw::Actions::Modified;
	// The source watch, scanned last, finds the directory gone, with what it listed in it.
	add( w3, "/w3/n69", D, n69 );
	add( w3, "/w3/n69/n104", D, n104 );
	add( w3, "/w3/n69/n27", D, n27 );
	add( w3, "/w3/n69/n27/n80", D, n80 );
	w3.GiveUp.emplace_back( at( n69, "/w3/n69" ), std::vector<efsw::FileInfoList>() );
	runPass( batch, { &w0, &w1, &w2, &w3 } );
	// Scanned after another watch, the destination waits a pass from its Delete on: the
	// directory's move does not, the move out of it does.
	add( w1, "/w1/d", M, d );
	add( w1, "/w1/n21", M, n21 );
	add( w1, "/w1/d/n118", A, n69 );
	add( w1, "/w1/d/n27", A, n27 );
	add( w1, "/w1/n21/n64", A, n64 );
	add( w1, "/w1/n21/n49", D, n49 );
	add( w1, "/w1/n21/n75", M, n75 );
	add( w1, "/w1/n21/n2", D, n2 );
	add( w1, "/w1/n21/n2/n44", D, n44 );
	add( w1, "/w1/n21/n2/n44/n92", D, n92 );
	add( w1, "/w1/n21/n2/n44/n67", D, n67 );
	add( w1, "/w1/n21/n75/n80", A, n80 );
	add( w1, "/w1/n21/n75/n64", D, n64 );
	w1.Tree = { at( n104, "/w1/d/n118/n104" ), at( n92, "/w1/d/n118/n92" ) };
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &w0, &w1, &w2, &w3 } );
	EXPECT_TRUE( replay.Errors.empty() );
	const std::set<std::string> expected = { "/w1/d", "/w1/d/n118", "/w1/d/n118/n104",
											 "/w1/d/n118/n92", "/w1/d/n27", "/w1/n21",
											 "/w1/n21/n64", "/w1/n21/n75", "/w1/n21/n75/n80" };
	EXPECT_TRUE( expected == replay.Paths );
}

// An entry leaves a directory for another watch, the directory moves to a third one, and the
// entry follows it there, all before their scans. The entry's own move takes it from where the
// directory's source listed it: in the directory's tree it then arrived, an Add, not a rename
// inside it. Its watch reports it gone on its next scan.
UTEST( FileActionBatch, EntryReturningIntoAMovedTreeAfterItsOwnMoveIsAnAdd ) {
	START_BATCH_TEST();
	const efsw::FileInfo d = file.make( "d", true );
	ReplayListener replay;
	FakeWatch w0( 4, batch, &replay );
	FakeWatch w1( 5, batch, &replay );
	FakeWatch w3( 6, batch, &replay );
	replay.Paths = { "/w3/d", "/w3/d/n20" };
	auto add = [&]( FakeWatch& w, const char* path, efsw::Action action, const efsw::FileInfo& info ) {
		std::string p( path );
		const size_t slash = p.rfind( '/' );
		w.report( p.substr( 0, slash + 1 ), p.substr( slash + 1 ), action, at( info, p ) );
	};
	add( w0, "/w0/n17/n28", efsw::Actions::Add, file.Info );
	add( w1, "/w1/n30", efsw::Actions::Add, d );
	w1.Tree = { at( file.Info, "/w1/n30/n28" ) };
	add( w3, "/w3/d", efsw::Actions::Delete, d );
	add( w3, "/w3/d/n20", efsw::Actions::Delete, file.Info );
	w3.GiveUp.emplace_back( at( d, "/w3/d" ), std::vector<efsw::FileInfoList>() );
	runPass( batch, { &w0, &w1, &w3 } );
	add( w0, "/w0/n17/n28", efsw::Actions::Delete, file.Info );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &w0, &w1, &w3 } );
	EXPECT_TRUE( replay.Errors.empty() );
	const std::set<std::string> expected = { "/w1/n30", "/w1/n30/n28" };
	EXPECT_TRUE( expected == replay.Paths );
}

// A directory moves from a watch to another, which then finds it removed, in one pass. Both give
// up its tree: the move is compared with the tree it left, which the second does not replace.
UTEST( FileActionBatch, DirectoryRemovedAfterItsMoveKeepsTheTreeItLeft ) {
	START_BATCH_TEST();
	const efsw::FileInfo directory = file.make( "n69", true );
	ReplayListener replay;
	FakeWatch w1( 4, batch, &replay );
	FakeWatch w0( 5, batch, &replay );
	replay.Paths = { "/w1/n69", "/w1/n69/file.txt" };
	w1.report( "/w1/", "n69", efsw::Actions::Delete, directory );
	std::vector<efsw::FileInfoList> evidence( 1 );
	evidence[0].push_back( at( file.Info, "/w1/n69/file.txt" ) );
	w1.GiveUp.emplace_back( at( directory, "/w1/n69" ), std::move( evidence ) );
	w0.report( "/w0/", "n69", efsw::Actions::Add, directory );
	w0.report( "/w0/n69/", "file.txt", efsw::Actions::Delete, file.Info );
	w0.report( "/w0/", "n69", efsw::Actions::Delete, directory );
	w0.GiveUp.emplace_back( at( directory, "/w0/n69" ), std::vector<efsw::FileInfoList>( 1 ) );
	w0.MissingTrees = { slashes( "/w0/n69" ), slashes( "/w0/n69/" ) };
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &w1, &w0 } );
	EXPECT_TRUE( replay.Errors.empty() );
	EXPECT_TRUE( replay.Paths.empty() );
}

// A directory moves to another watch. Its own watch finds it gone first, and gives up a directory
// inside it with that one's contents; the parent's then reports it deleted, its listing emptied.
// The directory's move is compared with what the one inside it held too.
UTEST( FileActionBatch, MovedDirectoryIsComparedWithTheTreesGivenUpInsideIt ) {
	START_BATCH_TEST();
	const efsw::FileInfo moved = file.make( "n86", true );
	const efsw::FileInfo inner = file.make( "d", true );
	const efsw::FileInfo left = file.make( "n81" );
	const efsw::FileInfo a = file.make( "n102" );
	const efsw::FileInfo b = file.make( "n19" );
	ReplayListener replay;
	FakeWatch w2( 4, batch, &replay );
	FakeWatch w0( 5, batch, &replay );
	replay.Paths = { "/w2/n86", "/w2/n86/n81", "/w2/n86/d", "/w2/n86/d/n102", "/w2/n86/d/n19" };
	w2.report( "/w2/n86/", "n81", efsw::Actions::Delete, at( left, "/w2/n86/n81" ) );
	w2.report( "/w2/n86/", "d", efsw::Actions::Delete, at( inner, "/w2/n86/d" ) );
	std::vector<efsw::FileInfoList> contents( 2 );
	contents[0] = { at( a, "/w2/n86/d/n102" ), at( b, "/w2/n86/d/n19" ) };
	w2.GiveUp.emplace_back( at( inner, "/w2/n86/d" ), std::move( contents ) );
	w2.report( "/w2/", "n86", efsw::Actions::Delete, at( moved, "/w2/n86" ) );
	w2.GiveUp.emplace_back( at( moved, "/w2/n86" ), std::vector<efsw::FileInfoList>( 1 ) );
	w0.report( "/w0/", "n86", efsw::Actions::Add, at( moved, "/w0/n86" ) );
	w0.report( "/w0/n86/", "d", efsw::Actions::Add, at( inner, "/w0/n86/d" ) );
	w0.report( "/w0/n86/d/", "n19", efsw::Actions::Add, at( b, "/w0/n86/d/n19" ) );
	w0.report( "/w0/", "n81", efsw::Actions::Add, at( left, "/w0/n81" ) );
	w0.Tree = { at( inner, "/w0/n86/d" ), at( a, "/w0/n86/d/n102" ), at( b, "/w0/n86/d/n19" ) };
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &w2, &w0 } );
	EXPECT_TRUE( replay.Errors.empty() );
	const std::set<std::string> expected = { "/w0/n86", "/w0/n86/d", "/w0/n86/d/n102",
											 "/w0/n86/d/n19", "/w0/n81" };
	EXPECT_TRUE( expected == replay.Paths );
}

// A Delete held to the next pass, whose directory the watch then finds renamed with the entry
// back in it under another name: the move, delivered after the rename, names its source where
// the rename put it.
UTEST( FileActionBatch, ReleasedSourceIsNamedAfterItsDirectoryRename ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "n118", true );
	efsw::FileInfo entry = file.make( "n118/n162", true );
	ReplayListener replay;
	FakeWatch other( 4, batch, &replay );
	FakeWatch watch( 5, batch, &replay );
	replay.Paths = { "/w2/n118", "/w2/n118/n162" };
	watch.report( "/w2/n118/", "n162", efsw::Actions::Delete, at( entry, "/w2/n118/n162" ) );
	runPass( batch, { &other, &watch } );
	watch.report( "/w2/", "n175", efsw::Actions::Moved, directory );
	watch.Next.back().Old = "n118";
	watch.report( "/w2/n175/", "n171", efsw::Actions::Add, entry );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &other, &watch } );
	const std::set<std::string> expected = { "/w2/n175", "/w2/n175/n171" };
	EXPECT_TRUE( expected == replay.Paths );
}

// An entry seen arriving in one watch, then renamed by another back where it came from and
// deleted from there: it did not leave from that name for the arrival, which is no move.
UTEST( FileActionBatch, ArrivalIsNotAMoveFromWhereItWasRenamedLater ) {
	START_BATCH_TEST();
	efsw::FileInfo directory = file.make( "n118", true );
	efsw::FileInfo entry = file.make( "n118/n162", true );
	ReplayListener replay;
	FakeWatch other( 4, batch, &replay );
	FakeWatch watch( 5, batch, &replay );
	replay.Paths = { "/w1/n163", "/w2/n118", "/w2/n118/n162" };
	other.report( "/w1/n163/", "n162", efsw::Actions::Add, at( entry, "/w1/n163/n162" ) );
	watch.report( "/w2/n118/", "n171", efsw::Actions::Moved, at( entry, "/w2/n118/n171" ) );
	watch.Next.back().Old = "n162";
	watch.report( "/w2/", "n118", efsw::Actions::Delete, directory );
	watch.report( "/w2/n118/", "n171", efsw::Actions::Delete, at( entry, "/w2/n118/n171" ) );
	runPass( batch, { &other, &watch } );
	other.report( "/w1/n163/", "n162", efsw::Actions::Delete, at( entry, "/w1/n163/n162" ) );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &other, &watch } );
	const std::set<std::string> expected = { "/w1/n163" };
	EXPECT_TRUE( expected == replay.Paths );
	EXPECT_TRUE( replay.Errors.empty() );
}

// A directory arrives in two watches at once, and leaves one of them: its identity has no single
// move, so it is delivered as an Add with what it holds. The files moved into it pair, but their
// moves wait for others that never resolve in the pass, and are split into their halves: the Adds
// that its contents already reported are not reported again.
UTEST( FileActionBatch, SplitMovesDoNotReportAgainWhatAnAddedDirectoryHeld ) {
	START_BATCH_TEST();
	auto dir = [&]( const char* name ) { return file.make( name, true ); };
	auto f = [&]( const char* name ) { return file.make( name ); };
	efsw::FileInfo n116 = dir( "n116" ), n135 = dir( "n135" ), n136 = dir( "n136" ), n97 = dir( "n97" ),
				   n151 = dir( "n151" ), n124 = dir( "n124" ), n122 = dir( "n122" ), n98 = dir( "n98" ),
				   n152 = dir( "n152" ), n156 = dir( "n156" );
	efsw::FileInfo n107 = f( "n107" ), n113 = f( "n113" ), n166 = f( "n166" ), n125 = f( "n125" ),
				   n163 = f( "n163" ), n119 = f( "n119" ), n118 = f( "n118" ), n185 = f( "n185" );
	ReplayListener replay;
	RescannedWatch w1( 1, batch, &replay );
	RescannedWatch w2( 2, batch, &replay );
	FakeWatch w3( 3, batch, &replay );
	replay.Paths = { "/w1/n106", "/w1/n106/n122", "/w1/n106/n122/n119", "/w2/n124", "/w2/n124/n152",
					 "/w2/n124/n152/n156", "/w2/n97", "/w2/n97/n116", "/w2/n97/n116/n135",
					 "/w2/n97/n116/n136", "/w2/n97/n116/n136/n107", "/w2/n97/n116/n136/n113",
					 "/w2/n97/n116/n136/n166", "/w2/n97/n151", "/w2/n97/n151/n125", "/w3/n98",
					 "/w3/n98/n118", "/w3/n98/n163" };
	auto add = [&]( FakeWatch& w, const char* path, efsw::Action action, const efsw::FileInfo& info ) {
		std::string p( path );
		const size_t slash = p.rfind( '/' );
		w.report( p.substr( 0, slash + 1 ), p.substr( slash + 1 ), action, at( info, p ) );
	};
	const efsw::Action A = efsw::Actions::Add, D = efsw::Actions::Delete, M = efsw::Actions::Modified;
	add( w1, "/w1/n106/n116", A, n116 );
	add( w1, "/w1/n106/n116/n135", A, n135 );
	add( w1, "/w1/n106/n116/n136", A, n136 );
	w1.Tree = { at( n135, "/w1/n106/n116/n135" ), at( n136, "/w1/n106/n116/n136" ) };
	{
		FakeWatch scratch( 9, batch, NULL );
		add( scratch, "/w1/n178", A, n125 );
		add( scratch, "/w1/n106", M, n122 );
		add( scratch, "/w1/n106/n116", D, n116 );
		add( scratch, "/w1/n106/n116/n135", D, n135 );
		add( scratch, "/w1/n106/n116/n136", D, n136 );
		add( scratch, "/w1/n106/n122", D, n122 );
		add( scratch, "/w1/n106/n122/n119", D, n119 );
		w1.RescanNext = scratch.Next;
	}
	add( w2, "/w2/n124", M, n124 );
	add( w2, "/w2/n97", D, n97 );
	w2.GiveUp.emplace_back( at( n97, "/w2/n97" ), std::vector<efsw::FileInfoList>() );
	add( w2, "/w2/n97/n116", D, n116 );
	add( w2, "/w2/n97/n151", D, n151 );
	add( w2, "/w2/n97/n116/n135", D, n135 );
	add( w2, "/w2/n97/n116/n136", D, n136 );
	add( w2, "/w2/n97/n116/n136/n107", D, n107 );
	add( w2, "/w2/n97/n116/n136/n113", D, n113 );
	add( w2, "/w2/n97/n116/n136/n166", D, n166 );
	add( w2, "/w2/n97/n151/n125", D, n125 );
	add( w2, "/w2/n124/n181", A, n116 );
	add( w2, "/w2/n124/n181/n135", A, n135 );
	add( w2, "/w2/n124/n181/n135/n176", A, n122 );
	add( w2, "/w2/n124/n181/n135/n176/n119", A, n119 );
	add( w2, "/w2/n124/n181/n136", A, n136 );
	add( w2, "/w2/n124/n181/n136/n107", A, n107 );
	add( w2, "/w2/n124/n181/n136/n113", A, n113 );
	add( w2, "/w2/n124/n181/n136/n163", A, n163 );
	add( w2, "/w2/n124/n181/n136/n166", A, n166 );
	w2.Tree = { at( n152, "/w2/n124/n152" ), at( n156, "/w2/n124/n152/n156" ),
				at( n135, "/w2/n124/n181/n135" ), at( n122, "/w2/n124/n181/n135/n176" ),
				at( n119, "/w2/n124/n181/n135/n176/n119" ), at( n136, "/w2/n124/n181/n136" ),
				at( n107, "/w2/n124/n181/n136/n107" ), at( n113, "/w2/n124/n181/n136/n113" ),
				at( n163, "/w2/n124/n181/n136/n163" ), at( n166, "/w2/n124/n181/n136/n166" ) };
	{
		FakeWatch scratch( 9, batch, NULL );
		add( scratch, "/w2/n185", A, n185 );
		add( scratch, "/w2/n124/n152", D, n152 );
		add( scratch, "/w2/n124/n152/n156", D, n156 );
		w2.RescanNext = scratch.Next;
		w2.RescanTree = w2.Tree;
	}
	add( w3, "/w3/n98", M, n98 );
	add( w3, "/w3/n98/n118", M, n118 );
	add( w3, "/w3/n98/n163", D, n163 );
	add( w3, "/w3/n98/n97", A, n97 );
	add( w3, "/w3/n98/n97/n151", A, n151 );
	w3.Tree = { at( n151, "/w3/n98/n97/n151" ) };
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &w1, &w2, &w3 } );
	EXPECT_TRUE( replay.Errors.empty() );
}

// A directory moves on inside a tree that moves to another watch, while entries of it move to a
// third one: the tree's changes report it added, and its Delete at the source is held to the next
// pass with the departures from it. There what remains of its move is that Delete: it waits for
// the moves out of it, or the listener would no longer find their sources.
UTEST( FileActionBatch, DeleteLeftOfAReportedDirectoryMoveWaitsForMovesOutOfIt ) {
	START_BATCH_TEST();
	auto dir = [&]( const char* name ) { return file.make( name, true ); };
	auto f = [&]( const char* name ) { return file.make( name ); };
	efsw::FileInfo n124 = dir( "n124" ), n152 = dir( "n152" ), n176 = dir( "n176" ), n136 = dir( "n136" ),
				   n97 = dir( "n97" ), n156 = dir( "n156" ), n151 = dir( "n151" ), n135 = dir( "n135" ),
				   n98 = dir( "n98" ), n122 = dir( "n122" ), n180 = dir( "n180" ), n106 = dir( "n106" );
	efsw::FileInfo n83 = f( "n83" ), n107 = f( "n107" ), n166 = f( "n166" ), n125 = f( "n125" ),
				   n111 = f( "n111" ), n113 = f( "n113" ), n163 = f( "n163" );
	ReplayListener replay;
	FakeWatch w1( 1, batch, &replay );
	FakeWatch w2( 2, batch, &replay );
	FakeWatch w3( 3, batch, &replay );
	replay.Paths = { "/w1/n106", "/w2/n124", "/w2/n124/n111", "/w2/n124/n152", "/w2/n124/n152/n156",
					 "/w2/n97", "/w2/n97/n116", "/w2/n97/n116/n135", "/w2/n97/n116/n136",
					 "/w2/n97/n116/n136/n107", "/w2/n97/n116/n136/n113", "/w2/n97/n116/n136/n166",
					 "/w2/n97/n151", "/w2/n97/n151/n125", "/w3/n98", "/w3/n98/n163", "/w3/n98/n83",
					 "/w3/n98/n122" };
	auto add = [&]( FakeWatch& w, const char* path, efsw::Action action, const efsw::FileInfo& info ) {
		std::string p( path );
		const size_t slash = p.rfind( '/' );
		w.report( p.substr( 0, slash + 1 ), p.substr( slash + 1 ), action, at( info, p ) );
	};
	const efsw::Action A = efsw::Actions::Add, D = efsw::Actions::Delete, M = efsw::Actions::Modified;
	add( w1, "/w1/n178", A, n124 );
	add( w1, "/w1/n178/n152", A, n152 );
	add( w1, "/w1/n178/n152/n83", A, n83 );
	add( w1, "/w1/n178/n152/n176", A, n176 );
	add( w1, "/w1/n178/n152/n176/n136", A, n136 );
	add( w1, "/w1/n178/n152/n176/n136/n107", A, n107 );
	add( w1, "/w1/n178/n152/n176/n136/n166", A, n166 );
	add( w1, "/w1/n178/n152/n176/n136/n181", A, n125 );
	add( w1, "/w1/n106", M, n106 );
	w1.Tree = { at( n152, "/w1/n178/n152" ), at( n83, "/w1/n178/n152/n83" ),
				at( n176, "/w1/n178/n152/n176" ), at( n136, "/w1/n178/n152/n176/n136" ),
				at( n107, "/w1/n178/n152/n176/n136/n107" ), at( n166, "/w1/n178/n152/n176/n136/n166" ),
				at( n125, "/w1/n178/n152/n176/n136/n181" ) };
	add( w2, "/w2/n97", M, n97 );
	add( w2, "/w2/n124", D, n124 );
	w2.GiveUp.emplace_back( at( n124, "/w2/n124" ), std::vector<efsw::FileInfoList>() );
	add( w2, "/w2/n124/n111", D, n111 );
	add( w2, "/w2/n124/n152", D, n152 );
	add( w2, "/w2/n124/n152/n156", D, n156 );
	add( w2, "/w2/n97/n151", M, n151 );
	add( w2, "/w2/n97/n116", D, n176 );
	w2.GiveUp.emplace_back( at( n176, "/w2/n97/n116" ), std::vector<efsw::FileInfoList>() );
	add( w2, "/w2/n97/n116/n135", D, n135 );
	add( w2, "/w2/n97/n116/n136", D, n136 );
	add( w2, "/w2/n97/n116/n136/n107", D, n107 );
	add( w2, "/w2/n97/n116/n136/n113", D, n113 );
	add( w2, "/w2/n97/n116/n136/n166", D, n166 );
	add( w2, "/w2/n97/n151/n125", D, n125 );
	add( w3, "/w3/n98", M, n98 );
	add( w3, "/w3/n98/n163", D, n163 );
	add( w3, "/w3/n98/n83", D, n83 );
	add( w3, "/w3/n98/n122", M, n122 );
	add( w3, "/w3/n98/n122/n113", A, n113 );
	add( w3, "/w3/n98/n122/n135", A, n135 );
	add( w3, "/w3/n98/n122/n135/n180", A, n180 );
	w3.Tree = { at( n113, "/w3/n98/n122/n113" ), at( n135, "/w3/n98/n122/n135" ),
				at( n180, "/w3/n98/n122/n135/n180" ) };
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &w1, &w2, &w3 } );
	EXPECT_TRUE( replay.Errors.empty() );
}

// A watch reports changes inside a directory, which then moves to a watch scanned after it, and a
// subdirectory with them moves out of it: a rescan of the first watch finds both gone. Its Delete
// inside the directory waits for the directory's move, but the changes found before the departure
// do not: they happened at the paths the listener still knows.
UTEST( FileActionBatch, ChangesFoundBeforeADirectoryLeftPrecedeItsMove ) {
	START_BATCH_TEST();
	efsw::FileInfo tree = file.make( "n74", true );
	efsw::FileInfo gone = file.make( "n74/n86", true );
	efsw::FileInfo inner = file.make( "n93", true );
	efsw::FileInfo added = file.make( "n98" );
	ReplayListener replay;
	RescannedWatch source( 4, batch, &replay );
	FakeWatch destination( 5, batch, &replay );
	replay.Paths = { "/w0/n74", "/w0/n74/n86", "/w0/n74/n93" };
	source.report( "/w0/n74/", "n86", efsw::Actions::Delete, at( gone, "/w0/n74/n86" ) );
	source.report( "/w0/n74/", "n93", efsw::Actions::Modified, at( inner, "/w0/n74/n93" ) );
	source.report( "/w0/n74/n93/", "n98", efsw::Actions::Add, at( added, "/w0/n74/n93/n98" ) );
	source.Tree = { at( inner, "/w0/n74/n93" ), at( added, "/w0/n74/n93/n98" ) };
	source.Snapshot = { tree.identity() };
	source.GiveUp.emplace_back( at( tree, "/w0/n74" ), std::vector<efsw::FileInfoList>() );
	{
		FakeWatch scratch( 6, batch, NULL );
		scratch.report( "/w0/", "n93", efsw::Actions::Add, at( inner, "/w0/n93" ) );
		scratch.report( "/w0/", "n74", efsw::Actions::Delete, at( tree, "/w0/n74" ) );
		scratch.report( "/w0/n74/", "n93", efsw::Actions::Delete, at( inner, "/w0/n74/n93" ) );
		scratch.report( "/w0/n74/n93/", "n98", efsw::Actions::Delete,
						at( added, "/w0/n74/n93/n98" ) );
		source.RescanNext = scratch.Next;
		source.RescanTree = { at( inner, "/w0/n93" ), at( added, "/w0/n93/n98" ) };
	}
	destination.report( "/w3/", "n74", efsw::Actions::Add, at( tree, "/w3/n74" ) );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &source, &destination } );
	const std::set<std::string> expected = { "/w0/n93", "/w0/n93/n98", "/w3/n74" };
	EXPECT_TRUE( expected == replay.Paths );
	EXPECT_TRUE( replay.Errors.empty() );
}

// An entry renamed between its listing and the look at its identity is reported without one. When
// the directory holding it moves to another watch, its Delete is part of that move: the tree's
// comparison still reports it deleted, though it cannot know where it went.
UTEST( FileActionBatch, EntryWithoutIdentityLeavingWithAMovedTreeIsReportedDeleted ) {
	START_BATCH_TEST();
	efsw::FileInfo tree = file.make( "t", true );
	efsw::FileInfo kept = file.make( "t/kept" );
	efsw::FileInfo unknown( "/nowhere/x" );
	ASSERT_EQ( 0u, (unsigned)unknown.Inode );
	ReplayListener replay;
	FakeWatch destination( 4, batch, &replay );
	FakeWatch source( 5, batch, &replay );
	replay.Paths = { "/w3/t", "/w3/t/kept" };
	source.report( "/w3/t/", "x", efsw::Actions::Add, at( unknown, "/w3/t/x" ) );
	runPass( batch, { &destination, &source } );
	destination.Tree = { at( kept, "/w1/t/kept" ) };
	destination.report( "/w1/", "t", efsw::Actions::Add, at( tree, "/w1/t" ) );
	source.report( "/w3/", "t", efsw::Actions::Delete, at( tree, "/w3/t" ) );
	source.GiveUp.emplace_back( at( tree, "/w3/t" ), std::vector<efsw::FileInfoList>() );
	source.report( "/w3/t/", "kept", efsw::Actions::Delete, at( kept, "/w3/t/kept" ) );
	source.report( "/w3/t/", "x", efsw::Actions::Delete, at( unknown, "/w3/t/x" ) );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &destination, &source } );
	const std::set<std::string> expected = { "/w1/t", "/w1/t/kept" };
	EXPECT_TRUE( expected == replay.Paths );
	EXPECT_TRUE( replay.Errors.empty() );
}

// As above, but the entry without identity is still in the tree where it arrived: it is the entry
// listed there, which the tree's comparison does not report deleted and added again.
// A directory arrives from another watch, its listing missing the identity of an entry renamed
// meanwhile, which then appears back: it is the same entry, not deleted. The watch's later
// Delete without identity of it, as the directory moves on, is the one the listener gets.
UTEST( FileActionBatch, EntryListedWithoutIdentityIsNotReportedDeleted ) {
	START_BATCH_TEST();
	efsw::FileInfo tree = file.make( "t", true );
	efsw::FileInfo kept = file.make( "t/kept" );
	efsw::FileInfo unknown( "/nowhere/kept" );
	ASSERT_EQ( 0u, (unsigned)unknown.Inode );
	ReplayListener replay;
	FakeWatch middle( 4, batch, &replay );
	FakeWatch source( 5, batch, &replay );
	FakeWatch last( 6, batch, &replay );
	replay.Paths = { "/w2/t", "/w2/t/kept" };
	middle.Tree = { at( unknown, "/w3/t/kept" ) };
	middle.report( "/w3/", "t", efsw::Actions::Add, at( tree, "/w3/t" ) );
	source.report( "/w2/", "t", efsw::Actions::Delete, at( tree, "/w2/t" ) );
	source.GiveUp.emplace_back( at( tree, "/w2/t" ), std::vector<efsw::FileInfoList>() );
	source.report( "/w2/t/", "kept", efsw::Actions::Delete, at( kept, "/w2/t/kept" ) );
	runPass( batch, { &middle, &source, &last } );
	const std::set<std::string> moved = { "/w3/t", "/w3/t/kept" };
	EXPECT_TRUE( moved == replay.Paths );
	last.Tree = { at( kept, "/w1/t/kept" ) };
	last.report( "/w1/", "t", efsw::Actions::Add, at( tree, "/w1/t" ) );
	middle.report( "/w3/", "t", efsw::Actions::Delete, at( tree, "/w3/t" ) );
	middle.GiveUp.emplace_back( at( tree, "/w3/t" ), std::vector<efsw::FileInfoList>() );
	middle.report( "/w3/t/", "kept", efsw::Actions::Delete, at( unknown, "/w3/t/kept" ) );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &middle, &source, &last } );
	const std::set<std::string> expected = { "/w1/t", "/w1/t/kept" };
	EXPECT_TRUE( expected == replay.Paths );
	EXPECT_TRUE( replay.Errors.empty() );
}

namespace {

// A registration nested in another, covering only one of a move's paths: both report that half,
// at the same path. The outer one, which reports both, gets the move; the inner one its half.
void checkNestedHalf( bool innerHasTheSource, bool innerFirst, int* utest_result ) {
	START_BATCH_TEST();
	TestListener outerListener, innerListener;
	FakeWatch outer( 4, batch, &outerListener );
	FakeWatch inner( 5, batch, &innerListener );
	const char* innerDirectory = innerHasTheSource ? "/w/inner/" : "/w/other/";
	outer.report( "/w/inner/", "file.txt", efsw::Actions::Delete, file.Info );
	outer.report( "/w/other/", "file.txt", efsw::Actions::Add, file.Info );
	inner.report( innerDirectory, "file.txt",
				  innerHasTheSource ? efsw::Actions::Delete : efsw::Actions::Add, file.Info );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, innerFirst ? std::vector<FakeWatch*>{ &inner, &outer }
								   : std::vector<FakeWatch*>{ &outer, &inner } );
	EXPECT_EQ( 1u, outerListener.getEventCount() );
	EXPECT_NE( -1, outerListener.indexOf( efsw::Actions::Moved, "file.txt" ) );
	EXPECT_EQ( 1u, innerListener.getEventCount() );
	EXPECT_NE( -1, innerListener.indexOf( innerHasTheSource ? efsw::Actions::Delete
															: efsw::Actions::Add,
										  "file.txt" ) );
}

} // namespace

UTEST( FileActionBatch, NestedWatchOfTheSourceKeepsItsDeleteAndTheOuterGetsTheMove ) {
	checkNestedHalf( true, false, utest_result );
	checkNestedHalf( true, true, utest_result );
}

UTEST( FileActionBatch, NestedWatchOfTheDestinationKeepsItsAddAndTheOuterGetsTheMove ) {
	checkNestedHalf( false, false, utest_result );
	checkNestedHalf( false, true, utest_result );
}

// An outer registration covers both paths of a move, one nested in it the source, another the
// destination: the outer gets the move, each nested one its half.
UTEST( FileActionBatch, NestedWatchesOfBothHalvesKeepThemAndTheOuterGetsTheMove ) {
	for ( int order = 0; order < 2; order++ ) {
		START_BATCH_TEST();
		TestListener outerListener, sourceListener, destinationListener;
		FakeWatch outer( 4, batch, &outerListener );
		FakeWatch source( 5, batch, &sourceListener );
		FakeWatch destination( 6, batch, &destinationListener );
		outer.report( "/w/src/", "file.txt", efsw::Actions::Delete, file.Info );
		outer.report( "/w/dst/", "file.txt", efsw::Actions::Add, file.Info );
		source.report( "/w/src/", "file.txt", efsw::Actions::Delete, file.Info );
		destination.report( "/w/dst/", "file.txt", efsw::Actions::Add, file.Info );
		for ( int pass = 0; pass < 3; pass++ )
			runPass( batch, order ? std::vector<FakeWatch*>{ &source, &destination, &outer }
								  : std::vector<FakeWatch*>{ &outer, &source, &destination } );
		EXPECT_EQ( 1u, outerListener.getEventCount() );
		EXPECT_NE( -1, outerListener.indexOf( efsw::Actions::Moved, "file.txt" ) );
		EXPECT_EQ( 1u, sourceListener.getEventCount() );
		EXPECT_NE( -1, sourceListener.indexOf( efsw::Actions::Delete, "file.txt" ) );
		EXPECT_EQ( 1u, destinationListener.getEventCount() );
		EXPECT_NE( -1, destinationListener.indexOf( efsw::Actions::Add, "file.txt" ) );
	}
}

// Two registrations, one nested in the other, both cover both paths of a move: each gets it.
UTEST( FileActionBatch, NestedWatchesCoveringBothHalvesEachGetTheMove ) {
	for ( int order = 0; order < 2; order++ ) {
		START_BATCH_TEST();
		TestListener outerListener, innerListener;
		FakeWatch outer( 4, batch, &outerListener );
		FakeWatch inner( 5, batch, &innerListener );
		for ( FakeWatch* watch : { &outer, &inner } ) {
			watch->report( "/w/in/src/", "file.txt", efsw::Actions::Delete, file.Info );
			watch->report( "/w/in/dst/", "file.txt", efsw::Actions::Add, file.Info );
		}
		for ( int pass = 0; pass < 3; pass++ )
			runPass( batch, order ? std::vector<FakeWatch*>{ &inner, &outer }
								  : std::vector<FakeWatch*>{ &outer, &inner } );
		for ( TestListener* each : { &outerListener, &innerListener } ) {
			EXPECT_EQ( 1u, each->getEventCount() );
			EXPECT_NE( -1, each->indexOf( efsw::Actions::Moved, "file.txt" ) );
		}
	}
}

// The same, for a directory with a file: each gets the directory's move alone.
// A directory moves within a registration nested in an outer one, and an entry moves into it
// from another nested registration. The outer registration gets both moves; the one the entry
// arrived in compares its directory's tree and gets the entry's Add, which it reports alone, not
// the outer registration's move.
UTEST( FileActionBatch, NestedRegistrationComparesItsTreeWithoutTheOuterRegistrationsMoves ) {
	for ( int order = 0; order < 2; order++ ) {
		START_BATCH_TEST();
		const efsw::FileInfo directory = file.make( "n31", true );
		ReplayListener outerReplay, intoReplay, fromReplay;
		FakeWatch outer( 4, batch, &outerReplay );
		FakeWatch into( 5, batch, &intoReplay );
		FakeWatch from( 6, batch, &fromReplay );
		outerReplay.Paths = { "/w/w1/d", "/w/w1/d/n31", "/w/w3/n46" };
		intoReplay.Paths = { "/w/w1/d", "/w/w1/d/n31" };
		fromReplay.Paths = { "/w/w3/n46" };
		from.report( "/w/w3/", "n46", efsw::Actions::Delete, at( file.Info, "/w/w3/n46" ) );
		for ( FakeWatch* watch : { &outer, &into } ) {
			watch->report( "/w/w1/d/", "n31", efsw::Actions::Delete, at( directory, "/w/w1/d/n31" ) );
			watch->report( "/w/w1/", "n31", efsw::Actions::Add, at( directory, "/w/w1/n31" ) );
			watch->GiveUp.emplace_back( at( directory, "/w/w1/d/n31" ),
										std::vector<efsw::FileInfoList>( 1 ) );
			watch->Tree = { at( file.Info, "/w/w1/n31/n92" ) };
		}
		outer.report( "/w/w3/", "n46", efsw::Actions::Delete, at( file.Info, "/w/w3/n46" ) );
		outer.report( "/w/w1/n31/", "n92", efsw::Actions::Add, at( file.Info, "/w/w1/n31/n92" ) );
		for ( int pass = 0; pass < 3; pass++ )
			runPass( batch, order ? std::vector<FakeWatch*>{ &into, &from, &outer }
								  : std::vector<FakeWatch*>{ &outer, &from, &into } );
		const std::set<std::string> arrived = { "/w/w1/d", "/w/w1/n31", "/w/w1/n31/n92" };
		EXPECT_TRUE( outerReplay.Errors.empty() );
		EXPECT_TRUE( arrived == outerReplay.Paths );
		EXPECT_TRUE( intoReplay.Errors.empty() );
		EXPECT_TRUE( arrived == intoReplay.Paths );
		EXPECT_TRUE( fromReplay.Errors.empty() );
		EXPECT_TRUE( fromReplay.Paths.empty() );
	}
}

// An outer registration reports an entry gone a pass before it finds where it went, while one
// nested in it, scanned later, reports the entry gone in that next pass. The outer one's Add is
// not the nested one's Delete's destination: the outer one reported that Delete itself. Each
// keeps its own events.
UTEST( FileActionBatch, OuterRegistrationsAddDoesNotPairANestedOnesDelete ) {
	START_BATCH_TEST();
	ReplayListener outerReplay, innerReplay;
	FakeWatch outer( 4, batch, &outerReplay );
	FakeWatch inner( 5, batch, &innerReplay );
	outer.Directory = slashes( "/w/" );
	outer.Recursive = true;
	inner.Directory = slashes( "/w/w1/" );
	inner.Recursive = true;
	outerReplay.Paths = { "/w/w1/f" };
	innerReplay.Paths = { "/w/w1/f" };
	outer.report( "/w/w1/", "f", efsw::Actions::Delete, at( file.Info, "/w/w1/f" ) );
	runPass( batch, { &outer, &inner } );
	outer.report( "/w/out/", "f", efsw::Actions::Add, at( file.Info, "/w/out/f" ) );
	inner.report( "/w/w1/", "f", efsw::Actions::Delete, at( file.Info, "/w/w1/f" ) );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, { &outer, &inner } );
	EXPECT_TRUE( outerReplay.Errors.empty() );
	EXPECT_TRUE( std::set<std::string>{ "/w/out/f" } == outerReplay.Paths );
	EXPECT_TRUE( innerReplay.Errors.empty() );
	EXPECT_TRUE( innerReplay.Paths.empty() );
}

UTEST( FileActionBatch, NestedWatchesCoveringAMovedDirectoryEachGetItsMove ) {
	for ( int order = 0; order < 2; order++ ) {
		START_BATCH_TEST();
		const efsw::FileInfo directory = file.make( "dir", true );
		TestListener outerListener, innerListener;
		FakeWatch outer( 4, batch, &outerListener );
		FakeWatch inner( 5, batch, &innerListener );
		for ( FakeWatch* watch : { &outer, &inner } ) {
			watch->report( "/w/in/src/", "dir", efsw::Actions::Delete, directory );
			watch->report( "/w/in/src/dir/", "file.txt", efsw::Actions::Delete, file.Info );
			watch->report( "/w/in/dst/", "dir", efsw::Actions::Add, directory );
			watch->report( "/w/in/dst/dir/", "file.txt", efsw::Actions::Add, file.Info );
		}
		for ( int pass = 0; pass < 3; pass++ )
			runPass( batch, order ? std::vector<FakeWatch*>{ &inner, &outer }
								  : std::vector<FakeWatch*>{ &outer, &inner } );
		for ( TestListener* each : { &outerListener, &innerListener } ) {
			EXPECT_EQ( 1u, each->getEventCount() );
			EXPECT_NE( -1, each->indexOf( efsw::Actions::Moved, "dir" ) );
		}
	}
}

namespace {

// A directory with a file moves inside an outer registration, while one nested in it covers
// only the source, or only the destination: the outer gets the directory's move alone, the
// nested one the directory's half and the file's.
void checkNestedDirectoryHalf( bool innerHasTheSource, bool innerFirst, int* utest_result ) {
	START_BATCH_TEST();
	const efsw::FileInfo directory = file.make( "dir", true );
	TestListener outerListener, innerListener;
	FakeWatch outer( 4, batch, &outerListener );
	FakeWatch inner( 5, batch, &innerListener );
	outer.report( "/w/inner/", "dir", efsw::Actions::Delete, directory );
	outer.report( "/w/inner/dir/", "file.txt", efsw::Actions::Delete, file.Info );
	outer.report( "/w/other/", "dir", efsw::Actions::Add, directory );
	outer.report( "/w/other/dir/", "file.txt", efsw::Actions::Add, file.Info );
	const efsw::Action half = innerHasTheSource ? efsw::Actions::Delete : efsw::Actions::Add;
	const std::string innerDirectory = innerHasTheSource ? "/w/inner/" : "/w/other/";
	inner.report( innerDirectory, "dir", half, directory );
	inner.report( innerDirectory + "dir/", "file.txt", half, file.Info );
	for ( int pass = 0; pass < 3; pass++ )
		runPass( batch, innerFirst ? std::vector<FakeWatch*>{ &inner, &outer }
								   : std::vector<FakeWatch*>{ &outer, &inner } );
	EXPECT_EQ( 1u, outerListener.getEventCount() );
	EXPECT_NE( -1, outerListener.indexOf( efsw::Actions::Moved, "dir" ) );
	EXPECT_EQ( 2u, innerListener.getEventCount() );
	EXPECT_NE( -1, innerListener.indexOf( half, "dir" ) );
	EXPECT_NE( -1, innerListener.indexOf( half, "file.txt" ) );
}

} // namespace

UTEST( FileActionBatch, NestedWatchOfAMovedDirectorysSourceKeepsTheDeletesInside ) {
	checkNestedDirectoryHalf( true, false, utest_result );
	checkNestedDirectoryHalf( true, true, utest_result );
}

UTEST( FileActionBatch, NestedWatchOfAMovedDirectorysDestinationKeepsTheAddsInside ) {
	checkNestedDirectoryHalf( false, false, utest_result );
	checkNestedDirectoryHalf( false, true, utest_result );
}
