#include "test_util.hpp"
#include "utest.h"
#include <efsw/base.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_KQUEUE

#include <efsw/FileWatcherKqueue.hpp>
#include <efsw/WatcherKqueue.hpp>

using namespace efsw_test;

namespace {

/// Creates a directory inside a watch's directory once it is listed, as a rename into it
/// right after its listing does.
struct ArrivingKqueue : efsw::FileWatcherKqueue {
	using efsw::FileWatcherKqueue::FileWatcherKqueue;

	std::string Listed;
	std::string Arriving;

	void directoryListed( const std::string& directory ) override {
		if ( directory == Listed && !Arriving.empty() ) {
			createDirectory( Arriving );
			Arriving.clear();
		}
	}
};

} // namespace

// A directory created inside a watched one, into which another arrives once it is listed: the
// new directory's events report the arrival, once.
UTEST( KqueueListing, EntryArrivingAfterTheListingIsReportedOnce ) {
	const std::string root = getTemporaryDirectory() + "_kq_listing";
	ASSERT_TRUE( createDirectory( root ) );
	TestListener listener;
	{
		efsw::FileWatcher owner;
		ArrivingKqueue backend( &owner, 100 );
		efsw::WatcherKqueue watch( 1, root, &listener, true, &backend );
		watch.addAll();
		ASSERT_TRUE( watch.initOK() );
		backend.Listed = root + "/created/";
		backend.Arriving = root + "/created/arrived";
		ASSERT_TRUE( createDirectory( root + "/created" ) );
		for ( int pass = 0; pass < 4; pass++ )
			watch.watch();
		EXPECT_TRUE( backend.Arriving.empty() );
		int added = 0;
		for ( const auto& event : listener.events )
			if ( std::get<0>( event ) == efsw::Actions::Add && std::get<1>( event ) == "arrived" )
				added++;
		EXPECT_EQ( 1, added );
	}
	removeDirectory( root );
}

#endif
