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

namespace {

std::vector<efsw_fuzz::Registration> fourRegistrations( bool outer ) {
	std::vector<efsw_fuzz::Registration> registrations{ { "/r/w0", true, true, "w0" },
														{ "/r/w1", true, true, "w1" } };
	if ( outer )
		registrations.push_back( { "/r", true, true, "root" } );
	return registrations;
}

} // namespace

// A move between registrations is one Moved event of the destination's: it stands for the
// source's half too.
UTEST( FuzzReplay, AMoveBetweenRegistrationsStandsForTheSourcesHalf ) {
	efsw_fuzz::Models models( fourRegistrations( false ), true, false );
	models.model( 0 ) = { "/r/w0/d", "/r/w0/d/f" };
	models.beginRound();
	std::vector<std::string> errors;
	models.apply( 1, efsw::Actions::Moved, "/r/w1/d", "/r/w0/d", errors );
	models.compare( 0, {}, errors );
	models.compare( 1, { "/r/w1/d", "/r/w1/d/f" }, errors );
	EXPECT_TRUE( errors.empty() );
}

// Registrations nested in another that covers a move each keep their half; the outer one gets
// the move.
UTEST( FuzzReplay, NestedRegistrationsKeepTheirHalvesOfAnOuterMove ) {
	efsw_fuzz::Models models( fourRegistrations( true ), true, false );
	models.model( 0 ) = { "/r/w0/f" };
	models.model( 2 ) = { "/r/w0", "/r/w1", "/r/w0/f" };
	models.beginRound();
	std::vector<std::string> errors;
	models.apply( 0, efsw::Actions::Delete, "/r/w0/f", "", errors );
	models.apply( 1, efsw::Actions::Add, "/r/w1/f", "", errors );
	models.apply( 2, efsw::Actions::Moved, "/r/w1/f", "/r/w0/f", errors );
	models.compare( 0, {}, errors );
	models.compare( 1, { "/r/w1/f" }, errors );
	models.compare( 2, { "/r/w0", "/r/w1", "/r/w1/f" }, errors );
	EXPECT_TRUE( errors.empty() );
}

// The outer registration's Moved does not stand for the half of a nested one: a nested
// registration that missed its Delete is caught.
UTEST( FuzzReplay, ANestedRegistrationMissingItsHalfFails ) {
	efsw_fuzz::Models models( fourRegistrations( true ), true, false );
	models.model( 0 ) = { "/r/w0/f" };
	models.model( 2 ) = { "/r/w0", "/r/w1", "/r/w0/f" };
	models.beginRound();
	std::vector<std::string> errors;
	models.apply( 1, efsw::Actions::Add, "/r/w1/f", "", errors );
	models.apply( 2, efsw::Actions::Moved, "/r/w1/f", "/r/w0/f", errors );
	models.compare( 0, {}, errors );
	ASSERT_EQ( errors.size(), (size_t)1 );
	EXPECT_STREQ( errors[0].c_str(), "extra in replay: /r/w0/f [w0]" );
}

// A registration that is not recursive covers only the entries of its directory.
UTEST( FuzzReplay, ARegistrationNotRecursiveCoversOnlyItsEntries ) {
	efsw_fuzz::Models models( { { "/r", false, true, "root" } }, true, false );
	EXPECT_TRUE( models.covers( 0, "/r/a" ) );
	EXPECT_FALSE( models.covers( 0, "/r/a/b" ) );
	EXPECT_FALSE( models.covers( 0, "/r" ) );
	EXPECT_FALSE( models.covers( 0, "/rx/a" ) );
	std::vector<std::string> errors;
	models.apply( 0, efsw::Actions::Add, "/r/a/b", "", errors );
	ASSERT_EQ( errors.size(), (size_t)1 );
	EXPECT_STREQ( errors[0].c_str(), "event outside its registration: /r/a/b [root]" );
}

// A Moved within one registration is checked against its own model only.
UTEST( FuzzReplay, AMovedFromAPathTheRegistrationLacksFails ) {
	efsw_fuzz::Models models( fourRegistrations( false ), true, false );
	models.beginRound();
	std::vector<std::string> errors;
	models.apply( 0, efsw::Actions::Moved, "/r/w0/b", "/r/w0/a", errors );
	ASSERT_EQ( errors.size(), (size_t)1 );
	EXPECT_STREQ( errors[0].c_str(), "Moved from missing /r/w0/a -> /r/w0/b [w0]" );
}

// The settle markers are left out of the models, but their events are checked: each must be an
// Add, a Delete or a Modified of a marker the registration covers.
UTEST( FuzzReplay, SettleMarkerEventsMustBeOfAMarkerTheRegistrationCovers ) {
	const std::string marker = ".efsw-fuzz-settle";
	efsw_fuzz::Models models( fourRegistrations( true ), true, false );
	std::vector<std::string> errors;
	models.checkMarker( 0, efsw::Actions::Add, "/r/w0/" + marker, "", marker, errors );
	models.checkMarker( 0, efsw::Actions::Modified, "/r/w0/" + marker, "", marker, errors );
	models.checkMarker( 2, efsw::Actions::Delete, "/r/w1/" + marker, "", marker, errors );
	models.checkMarker( 2, efsw::Actions::Add, "/r/" + marker, "", marker, errors );
	EXPECT_TRUE( errors.empty() );
	models.checkMarker( 1, efsw::Actions::Add, "/r/w0/" + marker, "", marker, errors );
	models.checkMarker( 0, efsw::Actions::Delete, "/r/w0/d/" + marker, "", marker, errors );
	ASSERT_EQ( errors.size(), (size_t)2 );
	const std::string expected0 =
		"settle marker outside its registration: /r/w0/" + marker + " [w1]";
	EXPECT_STREQ( errors[0].c_str(), expected0.c_str() );
	const std::string expected1 =
		"settle marker outside its registration: /r/w0/d/" + marker + " [w0]";
	EXPECT_STREQ( errors[1].c_str(), expected1.c_str() );
}

// A registration not recursive covers only the marker in its own directory.
UTEST( FuzzReplay, ARegistrationNotRecursiveCoversOnlyItsOwnSettleMarker ) {
	const std::string marker = ".efsw-fuzz-settle";
	efsw_fuzz::Models models( { { "/r/w0", true, true, "w0" }, { "/r", false, true, "root" } },
							  true, false );
	std::vector<std::string> errors;
	models.checkMarker( 1, efsw::Actions::Add, "/r/" + marker, "", marker, errors );
	EXPECT_TRUE( errors.empty() );
	models.checkMarker( 1, efsw::Actions::Add, "/r/w0/" + marker, "", marker, errors );
	ASSERT_EQ( errors.size(), (size_t)1 );
	const std::string expected0 =
		"settle marker outside its registration: /r/w0/" + marker + " [root]";
	EXPECT_STREQ( errors[0].c_str(), expected0.c_str() );
}

// Markers are never moved: a Moved from or onto one is wrong, even within its registration.
UTEST( FuzzReplay, AMovedOfASettleMarkerFails ) {
	const std::string marker = ".efsw-fuzz-settle";
	efsw_fuzz::Models models( fourRegistrations( false ), true, false );
	std::vector<std::string> errors;
	models.checkMarker( 0, efsw::Actions::Moved, "/r/w0/x", "/r/w0/" + marker, marker, errors );
	models.checkMarker( 0, efsw::Actions::Moved, "/r/w0/" + marker, "/r/w0/x", marker, errors );
	ASSERT_EQ( errors.size(), (size_t)2 );
	const std::string expected0 = "Moved of a settle marker /r/w0/" + marker + " -> /r/w0/x [w0]";
	EXPECT_STREQ( errors[0].c_str(), expected0.c_str() );
	const std::string expected1 = "Moved of a settle marker /r/w0/x -> /r/w0/" + marker + " [w0]";
	EXPECT_STREQ( errors[1].c_str(), expected1.c_str() );
}

UTEST( FuzzReplay, OnlyAFileNamedLikeTheMarkerIsOne ) {
	const std::string marker = ".efsw-fuzz-settle";
	EXPECT_TRUE( efsw_fuzz::Models::isMarker( "/r/" + marker, marker ) );
	EXPECT_FALSE( efsw_fuzz::Models::isMarker( "/r/x" + marker, marker ) );
	EXPECT_FALSE( efsw_fuzz::Models::isMarker( "/r/" + marker + "x", marker ) );
	EXPECT_FALSE( efsw_fuzz::Models::isMarker( marker, marker ) );
}
