#ifndef EFSW_FUZZ_REPLAY_HPP
#define EFSW_FUZZ_REPLAY_HPP

#include <efsw/efsw.hpp>

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

namespace efsw_fuzz {

struct Replay {

	/// Whether a Moved event from a path of the source registration to one of the destination
	/// is valid. Unknown registrations are errors, not indices into the option table. A rename
	/// within one directory is reported by every backend. A move between directories needs
	/// ReportCrossDirectoryMoves on both registrations, even when they are one, and a backend
	/// that ignores the option never reports one.
	/// @param sameDirectory Whether the source and the destination are in one directory.
	/// @param polling Whether the backend ignores the option: the generic one and kqueue, where
	/// they do not correlate moves.
	template <size_t Count>
	static bool allowsMove( int source, int destination, bool sameDirectory,
							const bool ( &opted )[Count], bool polling ) {
		return allowsMove( source, destination, sameDirectory,
						   std::vector<bool>( opted, opted + Count ), polling );
	}

	static bool allowsMove( int source, int destination, bool sameDirectory,
							const std::vector<bool>& opted, bool polling ) {
		if ( source < 0 || destination < 0 || static_cast<size_t>( source ) >= opted.size() ||
			 static_cast<size_t>( destination ) >= opted.size() )
			return false;
		if ( sameDirectory )
			return source == destination;
		return !polling && opted[source] && opted[destination];
	}
};

/// A registration: its directory, with '/' and without one at its end, whether it is recursive
/// and whether it opted in to ReportCrossDirectoryMoves.
struct Registration {
	std::string Directory;
	bool Recursive;
	bool Opted;
	std::string Name;
};

/// What the events of each registration say is in it, each registration on its own: a listener
/// of one registration must be able to keep its own view of the tree from its own events.
///
/// A Moved event a registration receives from a path it does not cover is a move between
/// registrations, whose source is a registration covering that path but not the destination:
/// the event stands for that registration's half too. Every other registration covering only
/// one of its paths gets its own half, as an Add or a Delete.
class Models {
  public:
	Models( std::vector<Registration> registrations, bool lenient, bool polling ) :
		mRegistrations( std::move( registrations ) ),
		mModels( mRegistrations.size() ),
		mDeleted( mRegistrations.size() ),
		mAdded( mRegistrations.size() ),
		mLenient( lenient ),
		mPolling( polling ) {
		for ( const Registration& registration : mRegistrations )
			mOpted.push_back( registration.Opted );
	}

	size_t size() const { return mRegistrations.size(); }

	const Registration& registration( size_t index ) const { return mRegistrations[index]; }

	/// Whether the registration reports the path: below its directory, and directly in it when
	/// it is not recursive.
	bool covers( size_t index, const std::string& path ) const {
		const Registration& registration = mRegistrations[index];
		const std::string& directory = registration.Directory;
		if ( path.size() <= directory.size() + 1 || path[directory.size()] != '/' ||
			 path.compare( 0, directory.size(), directory ) != 0 )
			return false;
		return registration.Recursive || path.find( '/', directory.size() + 1 ) == std::string::npos;
	}

	std::set<std::string>& model( size_t index ) { return mModels[index]; }

	/// Whether the path names a settle marker: a file of that name, in any directory.
	static bool isMarker( const std::string& path, const std::string& marker ) {
		return path.size() > marker.size() + 1 &&
			   path.compare( path.size() - marker.size() - 1, std::string::npos, "/" + marker ) ==
				   0;
	}

	/// Checks an event of a registration that names a settle marker. The markers are not part of
	/// the models: one is created and removed in each registration's directory, and never moved.
	/// So the event must be an Add, a Delete or a Modified of a marker the registration covers.
	/// A Moved event's old path is absolute.
	void checkMarker( size_t index, efsw::Action action, const std::string& path,
					  const std::string& old, const std::string& marker,
					  std::vector<std::string>& errors ) const {
		const std::string tag = " [" + mRegistrations[index].Name + "]";
		if ( action == efsw::Actions::Moved ) {
			errors.push_back( "Moved of a settle marker " + old + " -> " + path + tag );
			return;
		}
		bool created = false;
		for ( const Registration& registration : mRegistrations )
			created = created || path == registration.Directory + "/" + marker;
		if ( !created || !covers( index, path ) )
			errors.push_back( "settle marker outside its registration: " + path + tag );
	}

	/// Starts a round: the conventions of the polling backends are accepted within one.
	void beginRound() {
		for ( size_t i = 0; i < size(); i++ ) {
			mDeleted[i].clear();
			mAdded[i].clear();
		}
	}

	/// Applies an event of a registration. A Moved event's old path is absolute.
	void apply( size_t index, efsw::Action action, const std::string& path, const std::string& old,
				std::vector<std::string>& errors ) {
		const std::string tag = " [" + mRegistrations[index].Name + "]";
		if ( !covers( index, path ) ) {
			errors.push_back( "event outside its registration: " + path + tag );
			return;
		}
		std::set<std::string>& model = mModels[index];
		if ( action == efsw::Actions::Add ) {
			if ( model.count( path ) )
				errors.push_back( "Add of existing " + path + tag );
			model.insert( path );
			mAdded[index].insert( path );
		} else if ( action == efsw::Actions::Delete ) {
			if ( !model.count( path ) &&
				 !( mLenient && ( under( path, mDeleted[index] ) || under( path, mAdded[index] ) ) ) )
				errors.push_back( "Delete of missing " + path + tag );
			mDeleted[index].insert( path );
			eraseTree( model, path, NULL );
		} else if ( action == efsw::Actions::Moved ) {
			move( index, path, old, errors, tag );
		}
	}

	/// Compares a registration's model with what it covers of the real trees. In lenient mode,
	/// what a directory reported as an Add took in silently is taken in.
	void compare( size_t index, const std::set<std::string>& real,
				  std::vector<std::string>& errors ) {
		const std::string tag = " [" + mRegistrations[index].Name + "]";
		std::set<std::string>& model = mModels[index];
		for ( const std::string& path : real )
			if ( !model.count( path ) ) {
				if ( mLenient && under( path, mAdded[index] ) )
					model.insert( path );
				else
					errors.push_back( "missing from replay: " + path + tag );
			}
		for ( const std::string& path : model )
			if ( !real.count( path ) )
				errors.push_back( "extra in replay: " + path + tag );
	}

	static bool under( const std::string& path, const std::set<std::string>& roots ) {
		for ( const std::string& directory : roots )
			if ( path.compare( 0, directory.size() + 1, directory + "/" ) == 0 )
				return true;
		return false;
	}

  private:
	std::vector<Registration> mRegistrations;
	std::vector<bool> mOpted;
	std::vector<std::set<std::string>> mModels;
	// The conventions of the polling backends, accepted unless strict: a directory's Delete may
	// come before its children's, and a directory reported as Add takes in its contents silently.
	std::vector<std::set<std::string>> mDeleted, mAdded;
	bool mLenient;
	bool mPolling;

	static void eraseTree( std::set<std::string>& model, const std::string& path,
						   std::vector<std::string>* erased ) {
		auto it = model.lower_bound( path );
		while ( it != model.end() &&
				( *it == path || it->compare( 0, path.size() + 1, path + "/" ) == 0 ) ) {
			if ( erased )
				erased->push_back( *it );
			it = model.erase( it );
		}
	}

	/// The registration whose half a Moved event of index stands for: index itself when it covers
	/// the old path, or one that covers the old path but not the new one.
	int sourceOf( size_t index, const std::string& path, const std::string& old ) const {
		if ( covers( index, old ) )
			return static_cast<int>( index );
		for ( size_t i = 0; i < size(); i++ )
			if ( i != index && covers( i, old ) && !covers( i, path ) )
				return static_cast<int>( i );
		return -1;
	}

	void move( size_t index, const std::string& path, const std::string& old,
			   std::vector<std::string>& errors, const std::string& tag ) {
		const int source = sourceOf( index, path, old );
		const bool sameDirectory =
			old.substr( 0, old.rfind( '/' ) ) == path.substr( 0, path.rfind( '/' ) );
		if ( !Replay::allowsMove( source, static_cast<int>( index ), sameDirectory, mOpted,
								  mPolling ) )
			errors.push_back( "Moved between directories without the option: " + old + " -> " +
							  path + tag );
		std::set<std::string>& model = mModels[index];
		if ( model.count( path ) )
			errors.push_back( "Moved onto existing " + old + " -> " + path + tag );
		if ( source < 0 ) {
			errors.push_back( "Moved from outside the registrations " + old + " -> " + path + tag );
			model.insert( path );
			mAdded[index].insert( path );
			return;
		}
		std::set<std::string>& from = mModels[source];
		std::set<std::string>& addedFrom = mAdded[source];
		if ( !from.count( old ) && !( mLenient && under( old, addedFrom ) ) )
			errors.push_back( "Moved from missing " + old + " -> " + path + tag );
		std::vector<std::string> erased;
		eraseTree( from, old, &erased );
		std::vector<std::string> moved;
		for ( const std::string& entry : erased )
			moved.push_back( path + entry.substr( old.size() ) );
		std::set<std::string>& added = mAdded[index];
		// What the source took in silently, it brings without events.
		const bool silent = moved.empty() || addedFrom.count( old ) || under( old, addedFrom ) ||
							!mRegistrations[source].Recursive;
		// Directories taken in silently below the moved one move with it.
		std::vector<std::string> rebased;
		for ( auto entry = addedFrom.begin(); entry != addedFrom.end(); ) {
			if ( entry->compare( 0, old.size() + 1, old + "/" ) == 0 ) {
				rebased.push_back( path + entry->substr( old.size() ) );
				entry = addedFrom.erase( entry );
			} else {
				++entry;
			}
		}
		added.insert( rebased.begin(), rebased.end() );
		if ( silent )
			added.insert( path );
		if ( std::find( moved.begin(), moved.end(), path ) == moved.end() )
			moved.push_back( path );
		for ( const std::string& entry : moved )
			if ( covers( index, entry ) )
				model.insert( entry );
	}
};

} // namespace efsw_fuzz

#endif
