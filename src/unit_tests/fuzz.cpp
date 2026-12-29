#include "../fuzz/replay.hpp"
#include "utest.h"

UTEST( FuzzReplay, UnknownRegistrationsAreNotOptionIndices ) {
	const bool opted[]{ true, true, false };
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 0, -1, false, opted, false ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( -1, 0, false, opted, false ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( -1, -1, true, opted, false ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 0, 3, false, opted, false ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 3, 0, false, opted, false ) );
	EXPECT_TRUE( efsw_fuzz::Replay::allowsMove( 0, 1, false, opted, false ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 0, 2, false, opted, false ) );
}

// A registration without the option reports renames within a directory, but not moves between
// its directories.
UTEST( FuzzReplay, MovesBetweenDirectoriesOfOneRegistrationNeedTheOption ) {
	const bool opted[]{ true, false };
	EXPECT_TRUE( efsw_fuzz::Replay::allowsMove( 1, 1, true, opted, false ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 1, 1, false, opted, false ) );
	EXPECT_TRUE( efsw_fuzz::Replay::allowsMove( 0, 0, false, opted, false ) );
}

// The polling backends ignore the option: they only report renames within a directory.
UTEST( FuzzReplay, PollingBackendsOnlyRenameWithinADirectory ) {
	const bool opted[]{ true, true };
	EXPECT_TRUE( efsw_fuzz::Replay::allowsMove( 0, 0, true, opted, true ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 0, 0, false, opted, true ) );
	EXPECT_FALSE( efsw_fuzz::Replay::allowsMove( 0, 1, false, opted, true ) );
}
