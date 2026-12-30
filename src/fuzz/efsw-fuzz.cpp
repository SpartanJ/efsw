// efsw-fuzz: a real file system fuzzer, with a replay oracle, for the events efsw delivers.
//
// It makes random changes to real directories watched by efsw, then applies the events each
// registration was told about, in the order it was told, to that registration's own model of
// what it covers. Each model must end equal to the real trees it covers: a listener of one
// registration that can not keep its view from its own events was lied to. An event came in an
// order it can not apply, named a path that did not exist, or was missing.
//
// Layout, in a new directory of the system's temporary directory:
//   w0 .. w3  four recursive registrations. w0, w1 and w2 opt in to ReportCrossDirectoryMoves,
//             w3 does not, unless --optall.
//   out       not watched: entries moved there leave the watches, and may come back.
//   With --nested, the root itself is also registered, not recursively, with the option: the
//   w* directories are then nested registrations, and entries can move to and from the root.
//   With --outer, the root is registered recursively instead, with the option: it covers w0..w3
//   and out, each of w0..w3 is a registration nested in it, and both must keep their views.
//
// Each round makes 1 to --maxops random operations, each one of: create a file, make a
// directory, rename an entry (to any directory, sometimes to a new name), remove a tree, append
// to a file, or sleep part of a polling interval so that the operations spread over passes. Then
// each registration settles the round: a marker file is created in its directory and removed,
// and the round waits for both events of every registration. efsw's backends report the events
// of one registration in order, so by then it reported all the operations did to it: this holds
// for them, not for any backend. Then the events are applied to the models, and each model is
// compared with the trees.
//
// A Moved event a registration receives from a path it does not cover, a move between
// registrations, also stands for the half of the registration it left. Any other registration
// covering only one of its paths gets its own half, as an Add or a Delete. A move may always be
// reported as a Delete and an Add.
//
// Checks, each reported as an error of the round, with the registration's name:
//   - an Add of a path the model has, a Delete or Moved from a path it lacks, a Moved onto a path
//     it has;
//   - a Moved between registrations that did not both opt in, or on a polling backend, which
//     ignores the option;
//   - an event of one registration with a path outside it;
//   - a registration that did not report its settle marker's Add or Delete in time, or a marker
//     the fuzzer could not create or remove: the seed stops after that round;
//   - an event of an unknown registration, a marker event of a registration that does not cover
//     the marker, or a Moved from or onto a marker;
//   - the model and the real trees differ after the round ("missing from replay": a real entry
//     no event reported; "extra in replay": an entry the events left, which is gone).
//
// Two conventions of the polling backends are accepted, unless --strict: a directory's Delete
// may come before those of its contents, and a directory reported as an Add, or moved in from
// where nothing reported its contents, takes them in without events.
//
// A seed fixes the operations, not the timing: whether a seed fails can depend on how the
// operations fall into polling passes or inotify reads, and so on the load of the machine.
//
// Linux, macOS, the BSDs and Windows; on Windows it needs C++17, for std::filesystem.
// Usage: efsw-fuzz --help
#include "replay.hpp"
#include <efsw/efsw.hpp>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <filesystem>
#include <system_error>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

// The file system operations, with paths using '/' on every platform. On POSIX they are the
// system calls the fuzzer always used, so that a seed keeps giving the same operations; on
// Windows, std::filesystem, which accepts '/'.
#ifdef _WIN32
namespace fsys = std::filesystem;

bool isDirectory( const std::string& path ) {
	std::error_code error;
	return fsys::is_directory( fsys::symlink_status( fsys::u8path( path ), error ) );
}

bool isRegularFile( const std::string& path ) {
	std::error_code error;
	return fsys::is_regular_file( fsys::symlink_status( fsys::u8path( path ), error ) );
}

bool exists( const std::string& path ) {
	std::error_code error;
	return fsys::exists( fsys::symlink_status( fsys::u8path( path ), error ) );
}

/// The names in a directory, in the order the system lists them.
std::vector<std::string> names( const std::string& directory ) {
	std::vector<std::string> found;
	std::error_code error;
	for ( fsys::directory_iterator it( fsys::u8path( directory ), error ), end; !error && it != end;
		  it.increment( error ) )
		found.push_back( it->path().filename().u8string() );
	return found;
}

void makeDirectory( const std::string& path ) {
	std::error_code error;
	fsys::create_directory( fsys::u8path( path ), error );
}

/// @return Whether the file exists now.
bool createFile( const std::string& path ) {
	FILE* file = NULL;
	if ( 0 != _wfopen_s( &file, fsys::u8path( path ).c_str(), L"ab" ) || !file )
		return false;
	fclose( file );
	return true;
}

void appendToFile( const std::string& path ) {
	FILE* file = NULL;
	if ( 0 == _wfopen_s( &file, fsys::u8path( path ).c_str(), L"ab" ) && file ) {
		fputc( 'x', file );
		fclose( file );
	}
}

/// @return 0, or -1 as rename() does.
int renamePath( const std::string& source, const std::string& destination ) {
	std::error_code error;
	fsys::rename( fsys::u8path( source ), fsys::u8path( destination ), error );
	return error ? -1 : 0;
}

/// @return Whether the entry was removed.
bool removeEntry( const std::string& path, bool directory ) {
	(void)directory;
	std::error_code error;
	return fsys::remove( fsys::u8path( path ), error ) && !error;
}

/// A new directory in the temporary directory, by its resolved path with '/', or empty.
std::string makeRoot() {
	std::error_code error;
	const fsys::path temporary = fsys::temp_directory_path( error );
	if ( error )
		return "";
	std::random_device random;
	for ( int attempt = 0; attempt < 100; attempt++ ) {
		const fsys::path candidate = temporary / ( "efsw-fuzz-" + std::to_string( random() ) );
		if ( fsys::create_directory( candidate, error ) ) {
			const fsys::path resolved = fsys::canonical( candidate, error );
			return error ? "" : resolved.generic_u8string();
		}
	}
	return "";
}

/// efsw reports Windows paths with '\\': the model uses '/'.
std::string portable( std::string path ) {
	std::replace( path.begin(), path.end(), '\\', '/' );
	return path;
}

bool isAbsolute( const std::string& path ) {
	return ( !path.empty() && path[0] == '/' ) || ( path.size() > 2 && path[1] == ':' );
}
#else
bool isDirectory( const std::string& path ) {
	struct stat st;
	return lstat( path.c_str(), &st ) == 0 && S_ISDIR( st.st_mode );
}

bool isRegularFile( const std::string& path ) {
	struct stat st;
	return lstat( path.c_str(), &st ) == 0 && S_ISREG( st.st_mode );
}

bool exists( const std::string& path ) {
	struct stat st;
	return lstat( path.c_str(), &st ) == 0;
}

/// The names in a directory, in the order the system lists them.
std::vector<std::string> names( const std::string& directory ) {
	std::vector<std::string> found;
	if ( DIR* dir = opendir( directory.c_str() ) ) {
		while ( dirent* entry = readdir( dir ) ) {
			std::string name( entry->d_name );
			if ( name != "." && name != ".." )
				found.push_back( name );
		}
		closedir( dir );
	}
	return found;
}

void makeDirectory( const std::string& path ) {
	mkdir( path.c_str(), 0755 );
}

/// @return Whether the file exists now.
bool createFile( const std::string& path ) {
	int fd = open( path.c_str(), O_CREAT | O_WRONLY, 0644 );
	if ( fd < 0 )
		return false;
	close( fd );
	return true;
}

void appendToFile( const std::string& path ) {
	int fd = open( path.c_str(), O_WRONLY | O_APPEND );
	if ( fd >= 0 ) {
		if ( write( fd, "x", 1 ) < 0 ) {
		}
		close( fd );
	}
}

int renamePath( const std::string& source, const std::string& destination ) {
	return rename( source.c_str(), destination.c_str() );
}

/// @return Whether the entry was removed.
bool removeEntry( const std::string& path, bool directory ) {
	return 0 == ( directory ? rmdir( path.c_str() ) : unlink( path.c_str() ) );
}

/// A new directory in /tmp, by its resolved path, or empty.
std::string makeRoot() {
	char tmpl[] = "/tmp/efsw-fuzz-XXXXXX";
	if ( !mkdtemp( tmpl ) )
		return "";
	// Resolved: efsw reports real paths, and /tmp can be a symbolic link, as on macOS.
	char resolved[PATH_MAX];
	return realpath( tmpl, resolved ) ? std::string( resolved ) : std::string();
}

std::string portable( const std::string& path ) {
	return path;
}

bool isAbsolute( const std::string& path ) {
	return !path.empty() && path[0] == '/';
}
#endif

struct Event {
	efsw::WatchID id;
	std::string dir, file, old;
	efsw::Action action;
};

std::mutex gMutex;
std::vector<Event> gEvents;

/// Collects every event, from efsw's threads, for the round to replay.
struct Listener : efsw::FileWatchListener {
	void handleFileAction( efsw::WatchID id, const std::string& dir, const std::string& file,
						   efsw::Action action, const std::string& old ) override {
		std::lock_guard<std::mutex> lock( gMutex );
		gEvents.push_back( { id, portable( dir ), portable( file ), portable( old ), action } );
	}
};

std::string join( std::string dir, const std::string& file ) {
	if ( dir.empty() || dir.back() != '/' )
		dir += '/';
	return dir + file;
}

/// Adds the paths below abs, relative to it with a leading "/" prefixed by rel.
void listTree( const std::string& abs, const std::string& rel, std::set<std::string>& out ) {
	for ( const std::string& name : names( abs ) ) {
		std::string path = rel + "/" + name;
		out.insert( path );
		if ( isDirectory( abs + "/" + name ) )
			listTree( abs + "/" + name, path, out );
	}
}

void removeTree( const std::string& path ) {
	if ( !exists( path ) )
		return;
	if ( isDirectory( path ) ) {
		std::set<std::string> children;
		for ( const std::string& name : names( path ) )
			children.insert( path + "/" + name );
		for ( const std::string& child : children )
			removeTree( child );
		removeEntry( path, true );
	} else {
		removeEntry( path, false );
	}
}

const char* actionName( efsw::Action action ) {
	switch ( action ) {
		case efsw::Actions::Add:
			return "Add";
		case efsw::Actions::Delete:
			return "Delete";
		case efsw::Actions::Modified:
			return "Modified";
		case efsw::Actions::Moved:
			return "Moved";
	}
	return "?";
}

void usage( const char* program ) {
	printf( "Usage: %s [seed] [rounds] [options]\n"
			"\n"
			"Makes random changes to watched directories and replays the events efsw reports\n"
			"against them. Prints each failing round, then a summary line:\n"
			"  seed <seed>: <failing> failing rounds of <rounds>\n"
			"Stops after 3 failing rounds. Exits with 0 when no round failed, 1 when one did, and\n"
			"2 on a usage or setup error.\n"
			"\n"
			"  seed            the random seed, which fixes the operations (default 1)\n"
			"  rounds          the number of rounds (default 20)\n"
			"  --generic       use the generic (polling) backend instead of the native one\n"
			"  --ms N          the generic backend's polling interval, in ms (default 100)\n"
			"  --maxops N      at most N operations per round (default 8)\n"
			"  --optall        w3 opts in to ReportCrossDirectoryMoves too\n"
			"  --nested        also register the root, so that w0..w3 are nested registrations\n"
			"  --outer         also register the root recursively, over w0..w3 and out\n"
			"  --strict        do not accept the polling backends' conventions (see the source)\n"
			"  --verbose       also print the rounds that pass\n"
			"  --help          print this\n"
			"\n"
			"See src/fuzz/README.md.\n",
			program );
}

bool parseNumber( const char* text, int& value ) {
	char* end = NULL;
	long parsed = strtol( text, &end, 10 );
	if ( end == text || *end != '\0' || parsed < 0 || parsed > 1000000000L )
		return false;
	value = (int)parsed;
	return true;
}

void printRound( const std::vector<std::string>& operations, const std::vector<Event>& events,
				 std::map<efsw::WatchID, int>& registrationOf, bool withModified ) {
	for ( const std::string& operation : operations )
		printf( "  %s\n", operation.c_str() );
	if ( withModified )
		printf( "-- events:\n" );
	for ( const Event& event : events )
		if ( withModified || event.action != efsw::Actions::Modified )
			printf( "  [w%d] %s %s%s%s\n",
					registrationOf.count( event.id ) ? registrationOf[event.id] : -1,
					actionName( event.action ), join( event.dir, event.file ).c_str(),
					event.old.empty() ? "" : " from ", event.old.c_str() );
}

} // namespace

int main( int argc, char** argv ) {
	int seedValue = 1;
	int rounds = 20;
	bool generic = false;
	int ms = 100, maxops = 8;
	bool optAll = false;
	bool lenient = true;
	bool nested = false;
	bool outer = false;
	bool verbose = false;
	int positional = 0;
	for ( int i = 1; i < argc; i++ ) {
		const bool hasValue = i + 1 < argc;
		if ( !strcmp( argv[i], "--help" ) || !strcmp( argv[i], "-h" ) ) {
			usage( argv[0] );
			return 0;
		} else if ( !strcmp( argv[i], "--generic" ) ) {
			generic = true;
		} else if ( !strcmp( argv[i], "--ms" ) && hasValue && parseNumber( argv[i + 1], ms ) &&
					ms > 0 ) {
			i++;
		} else if ( !strcmp( argv[i], "--maxops" ) && hasValue &&
					parseNumber( argv[i + 1], maxops ) && maxops > 0 ) {
			i++;
		} else if ( !strcmp( argv[i], "--strict" ) ) {
			lenient = false;
		} else if ( !strcmp( argv[i], "--verbose" ) ) {
			verbose = true;
		} else if ( !strcmp( argv[i], "--nested" ) ) {
			nested = true;
		} else if ( !strcmp( argv[i], "--outer" ) ) {
			outer = true;
		} else if ( !strcmp( argv[i], "--optall" ) ) {
			optAll = true;
		} else if ( argv[i][0] != '-' && positional == 0 && parseNumber( argv[i], seedValue ) ) {
			positional++;
		} else if ( argv[i][0] != '-' && positional == 1 && parseNumber( argv[i], rounds ) ) {
			positional++;
		} else {
			fprintf( stderr, "%s: invalid argument '%s'\n\n", argv[0], argv[i] );
			usage( argv[0] );
			return 2;
		}
	}
	const unsigned seed = (unsigned)seedValue;
	if ( nested && outer ) {
		fprintf( stderr, "%s: --nested and --outer exclude each other\n", argv[0] );
		return 2;
	}
	// The root is registered: its entries are candidates of the operations.
	const bool rooted = nested || outer;

	const std::string root = makeRoot();
	if ( root.empty() ) {
		fprintf( stderr, "could not create the temporary directory\n" );
		return 2;
	}
	const int W = 4;
	std::vector<std::string> wroot;
	for ( int i = 0; i < W; i++ ) {
		wroot.push_back( root + "/w" + std::to_string( i ) );
		makeDirectory( wroot.back() );
	}
	makeDirectory( root + "/out" );

	// Every random draw below is part of what a seed reproduces: keep their number and order.
	std::mt19937 rng( seed );
	auto rnd = [&]( int n ) { return (int)( rng() % n ); };
	// Pre-populate a little.
	for ( int i = 0; i < W; i++ ) {
		makeDirectory( wroot[i] + "/d" );
		createFile( wroot[i] + "/d/f" );
		createFile( wroot[i] + "/g" );
	}

	Listener listener;
	// The worker is joined before its listener is destroyed, including callbacks caused by
	// removing the temporary tree at exit.
	efsw::FileWatcher fileWatcher( generic, ms );
	// The w* index of each registration, W for the root.
	std::map<efsw::WatchID, int> registrationOf;
	bool opted[W + 1];
	opted[W] = true;
	if ( rooted ) {
		std::vector<efsw::WatcherOption> options{
			efsw::WatcherOption( efsw::Options::ReportCrossDirectoryMoves, 1 ) };
		efsw::WatchID topId = fileWatcher.addWatch( root, &listener, outer, options );
		if ( topId < 0 ) {
			fprintf( stderr, "addWatch of the root failed: %ld\n", (long)topId );
			removeTree( root );
			return 2;
		}
		registrationOf[topId] = W;
	}
	for ( int i = 0; i < W; i++ ) {
		opted[i] = optAll || i < 3;
		std::vector<efsw::WatcherOption> options;
		if ( opted[i] )
			options.push_back( efsw::WatcherOption( efsw::Options::ReportCrossDirectoryMoves, 1 ) );
		efsw::WatchID id = fileWatcher.addWatch( wroot[i], &listener, true, options );
		if ( id < 0 ) {
			fprintf( stderr, "addWatch of %s failed: %ld\n", wroot[i].c_str(), (long)id );
			removeTree( root );
			return 2;
		}
		registrationOf[id] = i;
	}
	fileWatcher.watch();
	// Whether the backend polls: the generic one, or kqueue, which scans every --ms too. The
	// native backend, as efsw's base.hpp selects it: inotify on Linux, Windows' own, FSEvents on
	// macOS unless built with EFSW_FSEVENTS_NOT_SUPPORTED, the node monitor on Haiku, kqueue on
	// the BSDs and that macOS, and the generic one everywhere else. It sets the waits, not the random draws, which a
	// seed reproduces, and which moves the replay accepts.
#if defined( _WIN32 ) || defined( __HAIKU__ ) || \
	( defined( __linux__ ) && !defined( EFSW_KQUEUE ) ) || \
	( defined( __APPLE__ ) && !defined( EFSW_FSEVENTS_NOT_SUPPORTED ) )
	const bool polling = generic;
#else
	const bool polling = true;
#endif
	std::this_thread::sleep_for( std::chrono::milliseconds( polling ? 3 * ms : 100 ) );

	// What the events of each registration say is in it, against what it covers of the trees.
	std::vector<efsw_fuzz::Registration> registrations;
	for ( int i = 0; i < W; i++ )
		registrations.push_back( { wroot[i], true, opted[i], "w" + std::to_string( i ) } );
	if ( rooted )
		registrations.push_back( { root, outer, true, "root" } );
	const size_t R = registrations.size();
	efsw_fuzz::Models models( registrations, lenient, polling );
	// The file each registration settles a round with: see below. Never part of the trees.
	const std::string marker = ".efsw-fuzz-settle";
	auto isMarker = [&]( const std::string& path ) {
		return efsw_fuzz::Models::isMarker( path, marker );
	};
	auto snapshot = [&]( size_t r ) {
		std::set<std::string> paths;
		const efsw_fuzz::Registration& registration = models.registration( r );
		if ( registration.Recursive ) {
			std::set<std::string> relative;
			listTree( registration.Directory, "", relative );
			for ( const std::string& path : relative )
				paths.insert( registration.Directory + path );
		} else {
			for ( const std::string& name : names( registration.Directory ) )
				paths.insert( registration.Directory + "/" + name );
		}
		for ( auto it = paths.begin(); it != paths.end(); )
			it = isMarker( *it ) ? paths.erase( it ) : std::next( it );
		return paths;
	};
	for ( size_t r = 0; r < R; r++ )
		models.model( r ) = snapshot( r );
	// The index of each registration in the models.
	auto indexOf = [&]( efsw::WatchID id ) {
		auto it = registrationOf.find( id );
		return it == registrationOf.end() ? -1 : it->second;
	};

	int failures = 0;
	int nameCounter = 0;
	for ( int round = 0; round < rounds; round++ ) {
		std::vector<std::string> operations;
		int count = 1 + rnd( maxops );
		for ( int op = 0; op < count; op++ ) {
			// The candidates: every entry under w* and out, and the directories among them.
			std::set<std::string> relative;
			std::vector<std::string> all, dirs;
			for ( int i = 0; i < W; i++ ) {
				dirs.push_back( wroot[i] );
				relative.clear();
				listTree( wroot[i], "", relative );
				for ( const std::string& path : relative )
					all.push_back( wroot[i] + path );
			}
			dirs.push_back( root + "/out" );
			if ( rooted ) {
				dirs.push_back( root );
				for ( const std::string& name : names( root ) ) {
					if ( name == "out" || ( name.size() == 2 && name[0] == 'w' ) )
						continue;
					all.push_back( root + "/" + name );
					std::set<std::string> below;
					listTree( root + "/" + name, "", below );
					for ( const std::string& path : below )
						all.push_back( root + "/" + name + path );
				}
			}
			relative.clear();
			listTree( root + "/out", "", relative );
			for ( const std::string& path : relative )
				all.push_back( root + "/out" + path );
			for ( const std::string& path : all )
				if ( isDirectory( path ) )
					dirs.push_back( path );
			int kind = rnd( 10 );
			std::string name = "n" + std::to_string( nameCounter++ );
			char line[1024];
			if ( kind == 0 ) {
				std::string path = dirs[rnd( static_cast<int>( dirs.size() ) )] + "/" + name;
				createFile( path );
				snprintf( line, sizeof line, "create %s", path.c_str() );
			} else if ( kind == 1 ) {
				std::string path = dirs[rnd( static_cast<int>( dirs.size() ) )] + "/" + name;
				makeDirectory( path );
				snprintf( line, sizeof line, "mkdir %s", path.c_str() );
			} else if ( kind <= 6 && !all.empty() ) {
				std::string source = all[rnd( static_cast<int>( all.size() ) )];
				std::string into = dirs[rnd( static_cast<int>( dirs.size() ) )];
				// Not into itself; drawn again.
				if ( into.compare( 0, source.size() + 1, source + "/" ) == 0 || into == source ) {
					op--;
					continue;
				}
				std::string destination =
					into + "/" +
					( rnd( 3 ) == 0 ? name : source.substr( source.rfind( '/' ) + 1 ) );
				if ( exists( destination ) ) {
					op--;
					continue;
				}
				int result = renamePath( source, destination );
				snprintf( line, sizeof line, "rename %s -> %s (%d)", source.c_str(),
						  destination.c_str(), result );
			} else if ( kind == 7 && !all.empty() ) {
				std::string path = all[rnd( static_cast<int>( all.size() ) )];
				removeTree( path );
				snprintf( line, sizeof line, "rm -rf %s", path.c_str() );
			} else if ( kind == 8 && !all.empty() ) {
				std::string path = all[rnd( static_cast<int>( all.size() ) )];
				if ( isRegularFile( path ) ) {
					appendToFile( path );
					snprintf( line, sizeof line, "write %s", path.c_str() );
				} else {
					op--;
					continue;
				}
			} else {
				// Sleep a random part of a pass to split operations across passes.
				int pause = rnd( generic ? ms : 30 );
				std::this_thread::sleep_for( std::chrono::milliseconds( pause ) );
				snprintf( line, sizeof line, "sleep %d", pause );
			}
			operations.push_back( line );
		}
		// Settles the round: efsw's backends report the events of one registration in order, so
		// once it reported a marker file created after the operations, and then its removal, it
		// reported all they did to it. A registration that never reports them lost events, or
		// stalled: the round fails, and the seed stops, as its late events could settle the next
		// round. So does a marker the fuzzer could not create or remove, which no backend could
		// report.
		std::vector<std::string> errors;
		std::vector<Event> events;
		bool stop = false;
		{
			const int limit = polling ? std::max( 20000, 200 * ms ) : 20000;
			// The registrations whose marker the file system did not create or remove: not waited.
			std::vector<bool> failed( R, false );
			auto settle = [&]( efsw::Action action ) {
				std::vector<bool> seen( failed );
				size_t pending = (size_t)std::count( seen.begin(), seen.end(), false ), scanned = 0;
				for ( int waited = 0; pending > 0 && waited < limit; waited += 2 ) {
					std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
					std::lock_guard<std::mutex> lock( gMutex );
					for ( ; scanned < gEvents.size(); scanned++ ) {
						const Event& event = gEvents[scanned];
						const int r = indexOf( event.id );
						if ( r >= 0 && !seen[r] && event.action == action &&
							 join( event.dir, event.file ) ==
								 models.registration( r ).Directory + "/" + marker ) {
							seen[r] = true;
							pending--;
						}
					}
				}
				for ( size_t r = 0; r < R; r++ )
					if ( !seen[r] ) {
						errors.push_back( std::string( "no " ) + actionName( action ) +
										  " of the settle marker [" +
										  models.registration( r ).Name + "]" );
						stop = true;
					}
			};
			auto operate = [&]( bool create ) {
				for ( size_t r = 0; r < R; r++ ) {
					const std::string path = models.registration( r ).Directory + "/" + marker;
					if ( failed[r] || ( create ? createFile( path ) : removeEntry( path, false ) ) )
						continue;
					errors.push_back( std::string( "could not " ) +
									  ( create ? "create" : "remove" ) + " the settle marker " +
									  path + " [" + models.registration( r ).Name + "]" );
					failed[r] = true;
					stop = true;
				}
			};
			operate( true );
			settle( efsw::Actions::Add );
			operate( false );
			settle( efsw::Actions::Delete );
			std::lock_guard<std::mutex> lock( gMutex );
			events.swap( gEvents );
		}
		// Absolute between registrations, relative to the directory within one.
		auto oldPath = [&]( const Event& event ) {
			return event.action != efsw::Actions::Moved ? std::string()
				   : isAbsolute( event.old )			? event.old
														: join( event.dir, event.old );
		};
		// The registration of each event, and the marker's events, are checked before the marker's
		// are left out of the replay.
		for ( auto it = events.begin(); it != events.end(); ) {
			const int r = indexOf( it->id );
			const std::string path = join( it->dir, it->file );
			const std::string old = oldPath( *it );
			if ( r < 0 )
				errors.push_back( "event of an unknown registration: " + path );
			else if ( isMarker( path ) || ( !old.empty() && isMarker( old ) ) )
				models.checkMarker( r, it->action, path, old, marker, errors );
			else {
				++it;
				continue;
			}
			it = events.erase( it );
		}
		models.beginRound();
		for ( const Event& event : events )
			models.apply( indexOf( event.id ), event.action, join( event.dir, event.file ),
						  oldPath( event ), errors );
		std::vector<std::set<std::string>> real( R );
		for ( size_t r = 0; r < R; r++ ) {
			real[r] = snapshot( r );
			models.compare( r, real[r], errors );
		}
		if ( verbose && errors.empty() ) {
			printf( "--- seed %u round %d ok\n", seed, round );
			printRound( operations, events, registrationOf, false );
		}
		if ( !errors.empty() ) {
			failures++;
			printf( "=== seed %u round %d FAILED\n-- ops:\n", seed, round );
			printRound( operations, events, registrationOf, true );
			printf( "-- errors:\n" );
			for ( const std::string& error : errors )
				printf( "  %s\n", error.c_str() );
			fflush( stdout );
			// Resynchronized: the next round starts from the real trees.
			for ( size_t r = 0; r < R; r++ )
				models.model( r ) = real[r];
			if ( failures >= 3 || stop )
				break;
		}
	}
	printf( "seed %u: %d failing rounds of %d\n", seed, failures, rounds );
	removeTree( root );
	return failures ? 1 : 0;
}
