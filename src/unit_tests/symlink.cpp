#include "test_util.hpp"
#include "utest.h"
#include <filesystem>
#include <map>

using namespace efsw_test;

static bool symlinkUnavailable( const std::filesystem::filesystem_error& error ) {
#if defined( _WIN32 )
	const int code = error.code().value();
	// Win32 ERROR_ACCESS_DENIED, ERROR_CALL_NOT_IMPLEMENTED, ERROR_NOT_SUPPORTED,
	// and ERROR_PRIVILEGE_NOT_HELD respectively.
	return code == 5 || code == 38 || code == 50 || code == 120 || code == 1314 ||
		   error.code() == std::errc::function_not_supported ||
		   error.code() == std::errc::operation_not_supported ||
		   error.code() == std::errc::permission_denied;
#else
	return error.code() == std::errc::permission_denied ||
		   error.code() == std::errc::operation_not_supported;
#endif
}

// The backends that follow links: where they do, a link not followed fails a test. On Windows
// no backend follows them: the generic watcher sees no link there.
static bool followsLinks() {
#ifndef EFSW_PLATFORM
#error "followsLinks() needs efsw/base.hpp for EFSW_PLATFORM"
#endif
#if EFSW_PLATFORM == EFSW_PLATFORM_INOTIFY || EFSW_PLATFORM == EFSW_PLATFORM_KQUEUE || \
	EFSW_PLATFORM == EFSW_PLATFORM_HAIKU
	return true;
#elif EFSW_PLATFORM == EFSW_PLATFORM_WIN32
	return false;
#else
	return useGeneric;
#endif
}

UTEST( Symlink, FollowSymlinkToDirectory ) {
	std::string testDir = getTemporaryDirectory();
	std::string targetDir = testDir + "/real_target";
	std::string linkPath = testDir + "/link_to_target";

	EXPECT_TRUE( createDirectory( testDir ) );
	EXPECT_TRUE( createDirectory( targetDir ) );

	try {
		std::filesystem::create_symlink( targetDir, linkPath );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( testDir );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );

	fileWatcher.followSymlinks( true );

	efsw::WatchID watchId = fileWatcher.addWatch( testDir, &listener, true );
	EXPECT_TRUE( watchId > 0 );

	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, testDir ) );

	listener.clearEvents();

	std::string fileInTarget = targetDir + "/file.txt";
	EXPECT_TRUE( createFile( fileInTarget, "content" ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "file.txt" ) );

	listener.clearEvents();

	EXPECT_TRUE( writeFile( fileInTarget, "modified" ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Modified, "file.txt" ) );

	fileWatcher.removeWatch( testDir );
	removeDirectory( testDir );
}

UTEST( Symlink, SymlinkTargetOutsideScope ) {
	std::string testDir = getTemporaryDirectory();
	std::string outsideDir = getTemporaryDirectory() + "_outside";
	std::string linkPath = testDir + "/link_to_outside";

	EXPECT_TRUE( createDirectory( testDir ) );
	EXPECT_TRUE( createDirectory( outsideDir ) );

	try {
		std::filesystem::create_symlink( outsideDir, linkPath );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( testDir );
		removeDirectory( outsideDir );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );

	fileWatcher.followSymlinks( true );

	efsw::WatchID watchId = fileWatcher.addWatch( testDir, &listener, true );
	EXPECT_TRUE( watchId > 0 );

	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, testDir ) );

	listener.clearEvents();

	std::string fileInOutside = outsideDir + "/outside_file.txt";
	EXPECT_TRUE( createFile( fileInOutside, "content" ) );
	EXPECT_TRUE( waitForAllPending( listener, testDir ) );
	ASSERT_EQ( -1, listener.indexOf( efsw::Actions::Add, "outside_file.txt" ) );

	fileWatcher.removeWatch( testDir );
	removeDirectory( testDir );
	removeDirectory( outsideDir );
}

// A followed symbolic link to a directory outside the watch, moved out of the watch: what
// happens in its target, and in the target's subdirectories, is no longer reported. inotify
// watches the target at its own path, which is not below the link's.
UTEST( Symlink, FollowedLinkMovedOutStopsReporting ) {
	const std::string root = getTemporaryDirectory();
	const std::string watched = root + "/watched";
	const std::string outside = root + "/outside";
	const std::string away = root + "/away";
	EXPECT_TRUE( createDirectory( root ) );
	EXPECT_TRUE( createDirectory( watched ) );
	EXPECT_TRUE( createDirectory( outside ) );
	EXPECT_TRUE( createDirectory( outside + "/sub" ) );
	EXPECT_TRUE( createDirectory( away ) );

	try {
		std::filesystem::create_symlink( outside, watched + "/link" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	EXPECT_TRUE( fileWatcher.addWatch( watched, &listener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, watched ) );

	EXPECT_TRUE( createFile( outside + "/sub/before.txt", "x" ) );
	if ( !listener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) ) {
		fileWatcher.removeWatch( watched );
		removeDirectory( root );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the link" );
	}

	EXPECT_TRUE( renameFile( watched + "/link", away + "/link" ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	listener.clearEvents();

	EXPECT_TRUE( createFile( outside + "/after.txt", "x" ) );
	EXPECT_TRUE( createFile( outside + "/sub/after_sub.txt", "x" ) );
	EXPECT_TRUE( waitForAllPending( listener, watched ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Add, "after.txt" ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Add, "after_sub.txt" ) );

	fileWatcher.removeWatch( watched );
	removeDirectory( root );
}

// A followed link renamed into another directory of the watch, then moved out: its target is
// still reported after the rename, and no longer after the move.
UTEST( Symlink, FollowedLinkRenamedThenMovedOutStopsReporting ) {
	const std::string root = getTemporaryDirectory();
	const std::string watched = root + "/watched";
	const std::string outside = root + "/outside";
	const std::string away = root + "/away";
	EXPECT_TRUE( createDirectory( root ) );
	EXPECT_TRUE( createDirectory( watched ) );
	EXPECT_TRUE( createDirectory( watched + "/inner" ) );
	EXPECT_TRUE( createDirectory( outside ) );
	EXPECT_TRUE( createDirectory( away ) );

	try {
		std::filesystem::create_symlink( outside, watched + "/link" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	EXPECT_TRUE( fileWatcher.addWatch( watched, &listener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, watched ) );

	EXPECT_TRUE( createFile( outside + "/before.txt", "x" ) );
	if ( !listener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) ) {
		fileWatcher.removeWatch( watched );
		removeDirectory( root );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the link" );
	}

	EXPECT_TRUE( renameFile( watched + "/link", watched + "/inner/renamed" ) );
	// Twice: a scan reports the marker's Add before the link's Delete, and kqueue follows the
	// renamed link after that Delete. The second marker comes in a later pass.
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/renamed.txt", "x" ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "renamed.txt", 3000 ) );

	EXPECT_TRUE( renameFile( watched + "/inner/renamed", away + "/link" ) );
	// Its Delete: kqueue reports each directory apart, the marker's maybe before.
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Delete, "renamed", 3000 ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	listener.clearEvents();
	EXPECT_TRUE( createFile( outside + "/after.txt", "x" ) );
	EXPECT_TRUE( waitForAllPending( listener, watched ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Add, "after.txt" ) );

	fileWatcher.removeWatch( watched );
	removeDirectory( root );
}

namespace {

// Also keeps the directory of each event's file.
struct DirectoryListener : TestListener {
	std::mutex directoriesLock;
	std::map<std::string, std::string> directories;

	void handleFileAction( efsw::WatchID id, const std::string& dir, const std::string& filename,
						   efsw::Action action, const std::string& oldFilename = "" ) override {
		{
			std::lock_guard<std::mutex> lock( directoriesLock );
			directories[filename] = dir;
		}
		TestListener::handleFileAction( id, dir, filename, action, oldFilename );
	}

	std::string directoryOf( const std::string& filename ) {
		std::lock_guard<std::mutex> lock( directoriesLock );
		auto it = directories.find( filename );
		return it != directories.end() ? it->second : std::string();
	}
};

// Two links of the watch to one target: one of them is followed. With the one named first
// removed, then the other, the target is reported until both are gone.
void checkTwoLinksToOneTarget( const std::string& removedFirst, const std::string& removedLast,
							   int* utest_result ) {
	const std::string root = getTemporaryDirectory();
	const std::string watched = root + "/watched";
	const std::string outside = root + "/outside";
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( watched ) );
	ASSERT_TRUE( createDirectory( watched + "/a" ) );
	ASSERT_TRUE( createDirectory( watched + "/b" ) );
	ASSERT_TRUE( createDirectory( outside ) );
	try {
		std::filesystem::create_symlink( outside, watched + "/a/link" );
		std::filesystem::create_symlink( outside, watched + "/b/link" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	ASSERT_TRUE( fileWatcher.addWatch( watched, &listener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/before.txt", "x" ) );
	if ( !listener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) ) {
		fileWatcher.removeWatch( watched );
		removeDirectory( root );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the links" );
	}

	ASSERT_EQ( 0, std::remove( ( watched + removedFirst ).c_str() ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/kept.txt", "x" ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "kept.txt", 3000 ) );

	// Its Delete, not the first link's: kqueue reports each directory apart, the marker's maybe
	// before.
	listener.clearEvents();
	ASSERT_EQ( 0, std::remove( ( watched + removedLast ).c_str() ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Delete, "link", 3000 ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	listener.clearEvents();
	EXPECT_TRUE( createFile( outside + "/gone.txt", "x" ) );
	EXPECT_TRUE( waitForAllPending( listener, watched ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Add, "gone.txt" ) );

	fileWatcher.removeWatch( watched );
	removeDirectory( root );
}

// Two links of the watch to one target, in watched/a and watched/b. One of them, or its
// directory, is renamed, then the other link is removed: the target is still watched, through
// the renamed one.
void checkRenamedOtherLink( const std::string& renamedFrom, const std::string& renamedTo,
							const std::string& removed, int* utest_result ) {
	const std::string root = getTemporaryDirectory();
	const std::string watched = root + "/watched";
	const std::string outside = root + "/outside";
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( watched ) );
	ASSERT_TRUE( createDirectory( watched + "/a" ) );
	ASSERT_TRUE( createDirectory( watched + "/b" ) );
	ASSERT_TRUE( createDirectory( outside ) );
	try {
		std::filesystem::create_symlink( outside, watched + "/a/link" );
		std::filesystem::create_symlink( outside, watched + "/b/link" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	ASSERT_TRUE( fileWatcher.addWatch( watched, &listener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/before.txt", "x" ) );
	if ( !listener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) ) {
		fileWatcher.removeWatch( watched );
		removeDirectory( root );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the links" );
	}

	EXPECT_TRUE( renameFile( watched + renamedFrom, watched + renamedTo ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	ASSERT_EQ( 0, std::remove( ( watched + removed ).c_str() ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/kept.txt", "x" ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "kept.txt", 3000 ) );

	fileWatcher.removeWatch( watched );
	removeDirectory( root );
}

} // namespace

UTEST( Symlink, RemovingTheFirstOfTwoLinksKeepsTheTargetWatched ) {
	checkTwoLinksToOneTarget( "/a/link", "/b/link", utest_result );
}

UTEST( Symlink, RemovingTheSecondOfTwoLinksKeepsTheTargetWatched ) {
	checkTwoLinksToOneTarget( "/b/link", "/a/link", utest_result );
}

// A followed link's directory renamed: the target is still reported at its own path, which did
// not change.
UTEST( Symlink, FollowedLinkKeepsItsTargetPathWhenItsDirectoryIsRenamed ) {
	const std::string root = getTemporaryDirectory();
	const std::string watched = root + "/watched";
	const std::string outside = root + "/outside";
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( watched ) );
	ASSERT_TRUE( createDirectory( watched + "/parent" ) );
	ASSERT_TRUE( createDirectory( outside ) );
	try {
		std::filesystem::create_symlink( outside, watched + "/parent/link" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	DirectoryListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	ASSERT_TRUE( fileWatcher.addWatch( watched, &listener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/before.txt", "x" ) );
	if ( !listener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) ) {
		fileWatcher.removeWatch( watched );
		removeDirectory( root );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the link" );
	}

	EXPECT_TRUE( renameFile( watched + "/parent", watched + "/renamed" ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/after.txt", "x" ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "after.txt", 3000 ) );
	const std::string before = listener.directoryOf( "before.txt" );
	const std::string after = listener.directoryOf( "after.txt" );
	EXPECT_STREQ( before.c_str(), after.c_str() );

	fileWatcher.removeWatch( watched );
	removeDirectory( root );
}

UTEST( Symlink, RenamedOtherLinkKeepsTheTargetWatched ) {
	checkRenamedOtherLink( "/a/link", "/a/renamed", "/b/link", utest_result );
	checkRenamedOtherLink( "/b/link", "/b/renamed", "/a/link", utest_result );
}

UTEST( Symlink, OtherLinkInARenamedDirectoryKeepsTheTargetWatched ) {
	checkRenamedOtherLink( "/a", "/a2", "/b/link", utest_result );
	checkRenamedOtherLink( "/b", "/b2", "/a/link", utest_result );
}

// A followed link renamed: the target is still reported at its own path.
UTEST( Symlink, FollowedLinkKeepsItsTargetPathWhenItIsRenamed ) {
	const std::string root = getTemporaryDirectory();
	const std::string watched = root + "/watched";
	const std::string outside = root + "/outside";
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( watched ) );
	ASSERT_TRUE( createDirectory( outside ) );
	try {
		std::filesystem::create_symlink( outside, watched + "/link" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	DirectoryListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	ASSERT_TRUE( fileWatcher.addWatch( watched, &listener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/before.txt", "x" ) );
	if ( !listener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) ) {
		fileWatcher.removeWatch( watched );
		removeDirectory( root );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the link" );
	}

	EXPECT_TRUE( renameFile( watched + "/link", watched + "/renamed" ) );
	// Twice: kqueue may report the marker before the rename, in the scan that follows the link
	// again, which must finish before the target changes.
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/after.txt", "x" ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "after.txt", 3000 ) );
	const std::string before = listener.directoryOf( "before.txt" );
	const std::string after = listener.directoryOf( "after.txt" );
	EXPECT_STREQ( before.c_str(), after.c_str() );

	fileWatcher.removeWatch( watched );
	removeDirectory( root );
}

// A change in a followed link's target, which kqueue reports as a change of the link's
// directory too: under the link's name, which is the entry the watch has, not the target's.
UTEST( Symlink, FollowedLinkDirectoryChangeIsReportedUnderTheLinkName ) {
	const std::string root = getTemporaryDirectory();
	const std::string watched = root + "/watched";
	const std::string outside = root + "/outside";
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( watched ) );
	ASSERT_TRUE( createDirectory( outside ) );
	try {
		std::filesystem::create_symlink( outside, watched + "/link" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	ASSERT_TRUE( fileWatcher.addWatch( watched, &listener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/created.txt", "x" ) );
	if ( !listener.waitForActions( efsw::Actions::Add, "created.txt", 3000 ) ) {
		fileWatcher.removeWatch( watched );
		removeDirectory( root );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the link" );
	}
	EXPECT_TRUE( waitForAllPending( listener, watched ) );
	EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Modified, "outside" ) );

	fileWatcher.removeWatch( watched );
	removeDirectory( root );
}

namespace {

// A followed link to a directory with a file and a subdirectory holding another, outside the
// watch. Its target is removed first or not, then the link, or the directory holding it: the
// target's entries are reported deleted only when they are gone.
void checkRemovedLink( bool targetRemoved, bool withParent, int* utest_result ) {
	const std::string root = getTemporaryDirectory();
	const std::string watched = root + "/watched";
	const std::string outside = root + "/outside";
	const std::string holder = withParent ? watched + "/parent" : watched;
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( watched ) );
	if ( withParent )
		ASSERT_TRUE( createDirectory( holder ) );
	ASSERT_TRUE( createDirectory( outside ) );
	ASSERT_TRUE( createDirectory( outside + "/sub" ) );
	ASSERT_TRUE( createFile( outside + "/still.txt", "x" ) );
	ASSERT_TRUE( createFile( outside + "/sub/deep.txt", "x" ) );
	try {
		std::filesystem::create_symlink( outside, holder + "/link" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	ASSERT_TRUE( fileWatcher.addWatch( watched, &listener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/sub/before.txt", "x" ) );
	if ( !listener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) ) {
		fileWatcher.removeWatch( watched );
		removeDirectory( root );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the link" );
	}
	listener.clearEvents();

	// The target gone first, as its watch reports it: kqueue may otherwise see both go in one
	// pass, and remove the link's watch before that watch reports the target.
	if ( targetRemoved ) {
		removeDirectory( outside );
		EXPECT_TRUE( listener.waitForActions( efsw::Actions::Delete, "still.txt", 3000 ) );
	}
	if ( withParent ) {
		// Removes the link, not its target.
		removeDirectory( holder );
		EXPECT_TRUE( listener.waitForActions( efsw::Actions::Delete, "parent", 3000 ) );
	} else {
		ASSERT_EQ( 0, std::remove( ( watched + "/link" ).c_str() ) );
		EXPECT_TRUE( listener.waitForActions( efsw::Actions::Delete, "link", 3000 ) );
	}
	EXPECT_TRUE( waitForAllPending( listener, watched ) );
	const bool reported = listener.indexOf( efsw::Actions::Delete, "still.txt" ) != -1;
	EXPECT_EQ( targetRemoved, reported );
	if ( !targetRemoved ) {
		EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "sub" ) );
		EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "deep.txt" ) );
		EXPECT_EQ( -1, listener.indexOf( efsw::Actions::Delete, "before.txt" ) );
	}

	fileWatcher.removeWatch( watched );
	removeDirectory( root );
}

} // namespace

UTEST( Symlink, RemovingAFollowedLinkDoesNotReportItsIntactTargetDeleted ) {
	checkRemovedLink( false, false, utest_result );
}

UTEST( Symlink, RemovingAFollowedLinkAfterItsTargetReportsTheTargetsEntriesDeleted ) {
	checkRemovedLink( true, false, utest_result );
}

UTEST( Symlink, RemovingTheDirectoryOfAFollowedLinkDoesNotReportItsIntactTargetDeleted ) {
	checkRemovedLink( false, true, utest_result );
}

UTEST( Symlink, RemovingTheDirectoryOfAFollowedLinkAfterItsTargetReportsItsEntriesDeleted ) {
	checkRemovedLink( true, true, utest_result );
}

namespace {

// Two registrations follow links to one directory, which holds a link to a target: each
// registration follows that link too. The link renamed, each keeps the target watched. Both
// registration orders: each registration's watch of the directory must change its own link.
void checkLinkFollowedByTwoRegistrations( bool secondFirst, int* utest_result ) {
	const std::string root = getTemporaryDirectory();
	const std::string first = root + "/first";
	const std::string second = root + "/second";
	const std::string shared = root + "/shared";
	const std::string target = root + "/target";
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( first ) );
	ASSERT_TRUE( createDirectory( second ) );
	ASSERT_TRUE( createDirectory( shared ) );
	ASSERT_TRUE( createDirectory( target ) );
	try {
		std::filesystem::create_symlink( shared, first + "/link" );
		std::filesystem::create_symlink( shared, second + "/link" );
		std::filesystem::create_symlink( target, shared + "/inner" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener firstListener;
	TestListener secondListener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	if ( secondFirst )
		ASSERT_TRUE( fileWatcher.addWatch( second, &secondListener, true ) > 0 );
	ASSERT_TRUE( fileWatcher.addWatch( first, &firstListener, true ) > 0 );
	if ( !secondFirst )
		ASSERT_TRUE( fileWatcher.addWatch( second, &secondListener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( firstListener, first ) );
	EXPECT_TRUE( waitForPending( secondListener, second ) );
	EXPECT_TRUE( createFile( target + "/before.txt", "x" ) );
	const bool followed = firstListener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) &&
						  secondListener.waitForActions( efsw::Actions::Add, "before.txt", 3000 );
	if ( !followed ) {
		fileWatcher.removeWatch( first );
		fileWatcher.removeWatch( second );
		removeDirectory( root );
		// The generic watcher follows no link to a directory another registration watches.
		if ( useGeneric )
			UTEST_SKIP( "the generic watcher follows the links for one registration" );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the links" );
	}

	EXPECT_TRUE( renameFile( shared + "/inner", shared + "/renamed" ) );
	// Twice, as for one registration: kqueue may follow the renamed link a pass later.
	for ( int i = 0; i < 2; i++ ) {
		EXPECT_TRUE( waitForPending( firstListener, first ) );
		EXPECT_TRUE( waitForPending( secondListener, second ) );
	}
	EXPECT_TRUE( createFile( target + "/after.txt", "x" ) );
	EXPECT_TRUE( firstListener.waitForActions( efsw::Actions::Add, "after.txt", 3000 ) );
	EXPECT_TRUE( secondListener.waitForActions( efsw::Actions::Add, "after.txt", 3000 ) );

	fileWatcher.removeWatch( first );
	fileWatcher.removeWatch( second );
	removeDirectory( root );
}

} // namespace

// Two registrations follow links to two directories, the second registration the second
// directory first, and both follow a link in the first directory to a target. The link moved to
// the second directory, as one move: each registration's watch of each directory changes its
// own link, so the target stays watched for both.
UTEST( Symlink, LinkFollowedByTwoRegistrationsKeepsItsTargetWatchedForBothWhenMoved ) {
	const std::string root = getTemporaryDirectory();
	const std::string first = root + "/first";
	const std::string second = root + "/second";
	const std::string shared = root + "/shared";
	const std::string other = root + "/other";
	const std::string target = root + "/target";
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( first ) );
	ASSERT_TRUE( createDirectory( second ) );
	ASSERT_TRUE( createDirectory( shared ) );
	ASSERT_TRUE( createDirectory( other ) );
	ASSERT_TRUE( createDirectory( target ) );
	try {
		std::filesystem::create_symlink( shared, first + "/shared" );
		std::filesystem::create_symlink( shared, second + "/shared" );
		std::filesystem::create_symlink( target, shared + "/inner" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener firstListener;
	TestListener secondListener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	const std::vector<efsw::WatcherOption> moves{
		efsw::WatcherOption( efsw::Options::ReportCrossDirectoryMoves, 1 ) };
	ASSERT_TRUE( fileWatcher.addWatch( first, &firstListener, true, moves ) > 0 );
	ASSERT_TRUE( fileWatcher.addWatch( second, &secondListener, true, moves ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( firstListener, first ) );
	EXPECT_TRUE( waitForPending( secondListener, second ) );
	EXPECT_TRUE( createFile( target + "/before.txt", "x" ) );
	const bool followed = firstListener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) &&
						  secondListener.waitForActions( efsw::Actions::Add, "before.txt", 3000 );
	if ( !followed ) {
		fileWatcher.removeWatch( first );
		fileWatcher.removeWatch( second );
		removeDirectory( root );
		// The generic watcher follows no link to a directory another registration watches.
		if ( useGeneric )
			UTEST_SKIP( "the generic watcher follows the links for one registration" );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the links" );
	}

	// The second registration follows the other directory first. Twice each: kqueue may report
	// the marker in the scan that finds the link, before it follows it.
	try {
		std::filesystem::create_symlink( other, second + "/other" );
		EXPECT_TRUE( waitForPending( secondListener, second ) );
		EXPECT_TRUE( waitForPending( secondListener, second ) );
		std::filesystem::create_symlink( other, first + "/other" );
		EXPECT_TRUE( waitForPending( firstListener, first ) );
		EXPECT_TRUE( waitForPending( firstListener, first ) );
	} catch ( const std::filesystem::filesystem_error& ) {
		ASSERT_TRUE( false );
	}
	EXPECT_TRUE( createFile( other + "/followed.txt", "x" ) );
	EXPECT_TRUE( firstListener.waitForActions( efsw::Actions::Add, "followed.txt", 3000 ) );
	EXPECT_TRUE( secondListener.waitForActions( efsw::Actions::Add, "followed.txt", 3000 ) );

	EXPECT_TRUE( renameFile( shared + "/inner", other + "/inner" ) );
	for ( int i = 0; i < 2; i++ ) {
		EXPECT_TRUE( waitForPending( firstListener, first ) );
		EXPECT_TRUE( waitForPending( secondListener, second ) );
	}
	EXPECT_TRUE( createFile( target + "/after.txt", "x" ) );
	EXPECT_TRUE( firstListener.waitForActions( efsw::Actions::Add, "after.txt", 3000 ) );
	EXPECT_TRUE( secondListener.waitForActions( efsw::Actions::Add, "after.txt", 3000 ) );

	fileWatcher.removeWatch( first );
	fileWatcher.removeWatch( second );
	removeDirectory( root );
}

UTEST( Symlink, LinkFollowedByTwoRegistrationsKeepsItsTargetWatchedForBothWhenRenamed ) {
	checkLinkFollowedByTwoRegistrations( false, utest_result );
}

UTEST( Symlink, LinkFollowedByTwoRegistrationsKeepsItsTargetWatchedWhenRenamedInReverseOrder ) {
	checkLinkFollowedByTwoRegistrations( true, utest_result );
}

namespace {

// Two links of the watch to one target, in watched/a and watched/b. The directory of one of them
// leaves the watch, moved out or removed: the target is still watched, through the other link.
void checkLinkDirectoryLeaving( const std::string& leaving, bool removed, int* utest_result ) {
	const std::string root = getTemporaryDirectory();
	const std::string watched = root + "/watched";
	const std::string outside = root + "/outside";
	const std::string away = root + "/away";
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( watched ) );
	ASSERT_TRUE( createDirectory( watched + "/a" ) );
	ASSERT_TRUE( createDirectory( watched + "/b" ) );
	ASSERT_TRUE( createDirectory( outside ) );
	ASSERT_TRUE( createDirectory( away ) );
	try {
		std::filesystem::create_symlink( outside, watched + "/a/link" );
		std::filesystem::create_symlink( outside, watched + "/b/link" );
	} catch ( const std::filesystem::filesystem_error& error ) {
		if ( !symlinkUnavailable( error ) )
			throw;
		removeDirectory( root );
		UTEST_SKIP( "symbolic links are unavailable in this environment" );
	}

	TestListener listener;
	efsw::FileWatcher fileWatcher( useGeneric, 100 );
	fileWatcher.followSymlinks( true );
	fileWatcher.allowOutOfScopeLinks( true );
	ASSERT_TRUE( fileWatcher.addWatch( watched, &listener, true ) > 0 );
	fileWatcher.watch();
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/before.txt", "x" ) );
	if ( !listener.waitForActions( efsw::Actions::Add, "before.txt", 3000 ) ) {
		fileWatcher.removeWatch( watched );
		removeDirectory( root );
		ASSERT_FALSE( followsLinks() );
		UTEST_SKIP( "the backend does not follow the links" );
	}

	const std::string name( leaving.substr( 1 ) );
	if ( removed )
		EXPECT_TRUE( removeDirectory( watched + leaving ) );
	else
		EXPECT_TRUE( renameFile( watched + leaving, away + leaving ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Delete, name, 3000 ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( waitForPending( listener, watched ) );
	EXPECT_TRUE( createFile( outside + "/kept.txt", "x" ) );
	EXPECT_TRUE( listener.waitForActions( efsw::Actions::Add, "kept.txt", 3000 ) );

	fileWatcher.removeWatch( watched );
	removeDirectory( root );
}

} // namespace

UTEST( Symlink, MovingOutTheFirstLinksDirectoryKeepsTheTargetWatched ) {
	checkLinkDirectoryLeaving( "/a", false, utest_result );
}

UTEST( Symlink, MovingOutTheSecondLinksDirectoryKeepsTheTargetWatched ) {
	checkLinkDirectoryLeaving( "/b", false, utest_result );
}

UTEST( Symlink, RemovingTheFirstLinksDirectoryKeepsTheTargetWatched ) {
	checkLinkDirectoryLeaving( "/a", true, utest_result );
}

UTEST( Symlink, RemovingTheSecondLinksDirectoryKeepsTheTargetWatched ) {
	checkLinkDirectoryLeaving( "/b", true, utest_result );
}
