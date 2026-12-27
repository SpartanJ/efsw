#include "../fuzz/replay.hpp"
#include "utest.h"

UTEST( FuzzReplay, UnknownRegistrationsAreNotOptionIndices ) {
	const bool opted[]{ true, true, false };
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 0, -1, false, opted ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( -1, 0, false, opted ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( -1, -1, true, opted ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 0, 3, false, opted ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 3, 0, false, opted ) );
	EXPECT_TRUE( efsw_fuzz::Replay::allowsMove( 0, 1, false, opted ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 0, 2, false, opted ) );
}

// A registration without the option reports renames within a directory, but not moves between
// its directories.
UTEST( FuzzReplay, MovesBetweenDirectoriesOfOneRegistrationNeedTheOption ) {
	const bool opted[]{ true, false };
	EXPECT_TRUE( efsw_fuzz::Replay::allowsMove( 1, 1, true, opted ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 1, 1, false, opted ) );
	EXPECT_TRUE( efsw_fuzz::Replay::allowsMove( 0, 0, false, opted ) );
}
