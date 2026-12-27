#include "test_util.hpp"
#include "utest.h"
#include <efsw/base.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_KQUEUE

#include <efsw/FileWatcherKqueue.hpp>
#include <efsw/WatcherKqueue.hpp>

using namespace efsw_test;

// Directories inside a directory renamed before the scan change. kqueue scans the watches of
// subdirectories first, while their paths are still the old ones, which are gone: the changes
// must still be reported, at the new paths, after the rename. Nothing changes in the renamed
// directory itself, so that its rename is paired as a move.
UTEST( KqueueMovedDirectories, ChangeInsideARenamedDirectoryIsReportedAtItsNewPath ) {
	const std::string root = getTemporaryDirectory() + "_kq_renamed_parent";
	ASSERT_TRUE( createDirectory( root ) );
	ASSERT_TRUE( createDirectory( root + "/old" ) );
	ASSERT_TRUE( createDirectory( root + "/old/inner" ) );
	ASSERT_TRUE( createDirectory( root + "/old/inner/deeper" ) );
	TestListener listener;
	{
		efsw::FileWatcher owner;
		efsw::FileWatcherKqueue backend( &owner, 100 );
		efsw::WatcherKqueue watch( 1, root, &listener, true, &backend );
		watch.addAll();
		ASSERT_TRUE( watch.initOK() );
		ASSERT_TRUE( renameFile( root + "/old", root + "/new" ) );
		ASSERT_TRUE( createDirectory( root + "/new/inner/created" ) );
		ASSERT_TRUE( createFile( root + "/new/inner/deeper/file", "x" ) );
		watch.watch();
		const int moved = listener.indexOf( efsw::Actions::Moved, "new" );
		const int created = listener.indexOf( efsw::Actions::Add, "created" );
		const int file = listener.indexOf( efsw::Actions::Add, "file" );
		EXPECT_NE( -1, moved );
		EXPECT_LT( moved, created );
		EXPECT_LT( moved, file );
		EXPECT_TRUE( listener.checkEvent( efsw::Actions::Add, "created" ) );
		ASSERT_TRUE( createFile( root + "/new/inner/created/later", "x" ) );
		watch.watch();
		EXPECT_NE( -1, listener.indexOf( efsw::Actions::Add, "later" ) );
	}
	removeDirectory( root );
}

#endif
