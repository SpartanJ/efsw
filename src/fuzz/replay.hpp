#ifndef EFSW_FUZZ_REPLAY_HPP
#define EFSW_FUZZ_REPLAY_HPP

#include <cstddef>

namespace efsw_fuzz {

struct Replay {

	/// Whether a Moved event from a path of the source registration to one of the destination
	/// is valid. Unknown registrations are errors, not indices into the option table. A rename
	/// within one directory is reported by every backend. A move between directories needs
	/// ReportCrossDirectoryMoves on both registrations, even when they are one, and the polling
	/// backends, which ignore the option, never report one.
	/// @param sameDirectory Whether the source and the destination are in one directory.
	/// @param polling Whether the backend is the generic one, or kqueue.
	template <size_t Count>
	static bool allowsMove( int source, int destination, bool sameDirectory,
							const bool ( &opted )[Count], bool polling ) {
		if ( source < 0 || destination < 0 || static_cast<size_t>( source ) >= Count ||
			 static_cast<size_t>( destination ) >= Count )
			return false;
		if ( sameDirectory )
			return source == destination;
		return !polling && opted[source] && opted[destination];
	}
};

} // namespace efsw_fuzz

#endif
