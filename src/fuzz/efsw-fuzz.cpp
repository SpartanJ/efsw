// efsw-fuzz: a real file system fuzzer, with a replay oracle, for the events efsw delivers.
//
// It makes random changes to real directories watched by efsw, then applies the events it was
// told about, in the order it was told, to a model of the watched trees. The model must end
// equal to the real trees. A listener that can not rebuild the tree from the events was lied to:
// an event came in an order it can not apply, named a path that did not exist, or was missing.
//
// This is what found most of the ordering bugs of Options::ReportCrossDirectoryMoves on the
// polling backends: see README.md next to this file for how to run it, read its output, and
// compare two builds.
//
// Layout, in a new directory of the system's temporary directory:
//   w0 .. w3  four recursive registrations. w0, w1 and w2 opt in to ReportCrossDirectoryMoves,
//             w3 does not, unless --optall.
//   out       not watched: entries moved there leave the watches, and may come back.
//   With --nested, the root itself is also registered, not recursively, with the option: the
//   w* directories are then nested registrations, and entries can move to and from the root.
//
// Each round makes 1 to --maxops random operations, each one of: create a file, make a
// directory, rename an entry (to any directory, sometimes to a new name), remove a tree, append
// to a file, or sleep part of a polling interval so that the operations spread over passes. It
// then waits for the events, applies them to the model, and compares the model with the trees.
//
// Checks, each reported as an error of the round:
//   - an Add of a path the model has, a Delete or Moved from a path it lacks, a Moved onto a path
//     it has;
//   - a Moved between registrations that did not both opt in;
//   - an event of one registration with a path outside it;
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

void createFile( const std::string& path ) {
	FILE* file = NULL;
	if ( 0 == _wfopen_s( &file, fsys::u8path( path ).c_str(), L"ab" ) && file )
		fclose( file );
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

void removeEntry( const std::string& path, bool directory ) {
	(void)directory;
	std::error_code error;
	fsys::remove( fsys::u8path( path ), error );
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

void createFile( const std::string& path ) {
	close( open( path.c_str(), O_CREAT | O_WRONLY, 0644 ) );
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

void removeEntry( const std::string& path, bool directory ) {
	if ( directory )
		rmdir( path.c_str() );
	else
		unlink( path.c_str() );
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
	if ( nested ) {
		std::vector<efsw::WatcherOption> options{
			efsw::WatcherOption( efsw::Options::ReportCrossDirectoryMoves, 1 ) };
		efsw::WatchID topId = fileWatcher.addWatch( root, &listener, false, options );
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
	// macOS unless built with EFSW_FSEVENTS_NOT_SUPPORTED, kqueue on the BSDs and that macOS,
	// and the generic one everywhere else. It sets the waits, not the random draws, which a
	// seed reproduces, and which moves the replay accepts.
#if defined( _WIN32 ) || ( defined( __linux__ ) && !defined( EFSW_KQUEUE ) ) || \
	( defined( __APPLE__ ) && !defined( EFSW_FSEVENTS_NOT_SUPPORTED ) )
	const bool polling = generic;
#else
	const bool polling = true;
#endif
	std::this_thread::sleep_for( std::chrono::milliseconds( polling ? 3 * ms : 100 ) );

	// What the events say is there: absolute paths under the watched directories.
	std::set<std::string> model;
	auto snapshot = [&]() {
		std::set<std::string> paths;
		for ( int i = 0; i < W; i++ ) {
			std::set<std::string> relative;
			listTree( wroot[i], "", relative );
			for ( const std::string& path : relative )
				paths.insert( wroot[i] + path );
		}
		if ( nested )
			for ( const std::string& name : names( root ) )
				paths.insert( root + "/" + name );
		return paths;
	};
	model = snapshot();
	// The registration a path belongs to: its w* index, W for an entry of the root, or -1.
	auto registrationOfPath = [&]( const std::string& path ) {
		if ( nested && path.compare( 0, root.size() + 1, root + "/" ) == 0 &&
			 path.find( '/', root.size() + 1 ) == std::string::npos )
			return W;
		for ( int i = 0; i < W; i++ )
			if ( path.compare( 0, wroot[i].size() + 1, wroot[i] + "/" ) == 0 )
				return i;
		return -1;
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
			if ( nested ) {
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
		// Waits for the events: up to two more polling passes and a margin, or for inotify's
		// batches. Then, while events still arrive, until three polling intervals pass with none:
		// a loaded machine can deliver held events later. Bounded, so that a backend reporting
		// without end still ends the round.
		const int settle = polling ? 5 * ms : 150;
		std::this_thread::sleep_for( std::chrono::milliseconds( settle ) );
		{
			const int quiet = polling ? 3 * ms : 100;
			size_t seen = 0;
			{
				std::lock_guard<std::mutex> lock( gMutex );
				seen = gEvents.size();
			}
			for ( int waited = 0; waited < 20 * settle; waited += quiet ) {
				std::this_thread::sleep_for( std::chrono::milliseconds( quiet ) );
				std::lock_guard<std::mutex> lock( gMutex );
				if ( gEvents.size() == seen )
					break;
				seen = gEvents.size();
			}
		}
		std::vector<Event> events;
		{
			std::lock_guard<std::mutex> lock( gMutex );
			events.swap( gEvents );
		}
		std::vector<std::string> errors;
		// The conventions of the polling backends, accepted unless --strict: a directory's Delete
		// may come before its children's, and a directory reported as Add takes in its contents
		// silently.
		std::set<std::string> deletedDirs, addedDirs;
		auto under = []( const std::string& path, const std::set<std::string>& roots ) {
			for ( const std::string& directory : roots )
				if ( path.compare( 0, directory.size() + 1, directory + "/" ) == 0 )
					return true;
			return false;
		};
		for ( const Event& event : events ) {
			int registration = registrationOf.count( event.id ) ? registrationOf[event.id] : -1;
			std::string path = join( event.dir, event.file );
			if ( registration < 0 || registrationOfPath( path ) != registration ) {
				errors.push_back( "event outside its registration: " + path );
				continue;
			}
			if ( event.action == efsw::Actions::Add ) {
				if ( model.count( path ) )
					errors.push_back( "Add of existing " + path );
				model.insert( path );
				addedDirs.insert( path );
			} else if ( event.action == efsw::Actions::Delete ) {
				if ( !model.count( path ) &&
					 !( lenient && ( under( path, deletedDirs ) || under( path, addedDirs ) ) ) )
					errors.push_back( "Delete of missing " + path );
				deletedDirs.insert( path );
				auto it = model.lower_bound( path );
				while ( it != model.end() &&
						( *it == path || it->compare( 0, path.size() + 1, path + "/" ) == 0 ) )
					it = model.erase( it );
			} else if ( event.action == efsw::Actions::Moved ) {
				// Absolute between registrations, relative to the directory within one.
				std::string old =
					isAbsolute( event.old ) ? event.old : join( event.dir, event.old );
				int oldRegistration = registrationOfPath( old );
				const bool sameDirectory =
					old.substr( 0, old.rfind( '/' ) ) == path.substr( 0, path.rfind( '/' ) );
				if ( !efsw_fuzz::Replay::allowsMove( oldRegistration, registration, sameDirectory,
													 opted, polling ) )
					errors.push_back( "Moved between directories without the option: " + old +
									  " -> " + path );
				if ( !model.count( old ) && !( lenient && under( old, addedDirs ) ) )
					errors.push_back( "Moved from missing " + old + " -> " + path );
				if ( model.count( path ) )
					errors.push_back( "Moved onto existing " + old + " -> " + path );
				std::vector<std::string> moved;
				auto it = model.lower_bound( old );
				while ( it != model.end() &&
						( *it == old || it->compare( 0, old.size() + 1, old + "/" ) == 0 ) ) {
					moved.push_back( path + it->substr( old.size() ) );
					it = model.erase( it );
				}
				if ( moved.empty() || addedDirs.count( old ) || under( old, addedDirs ) )
					addedDirs.insert( path );
				// Directories taken in silently below the moved one move with it.
				{
					std::vector<std::string> rebased;
					for ( auto added = addedDirs.begin(); added != addedDirs.end(); ) {
						if ( added->compare( 0, old.size() + 1, old + "/" ) == 0 ) {
							rebased.push_back( path + added->substr( old.size() ) );
							added = addedDirs.erase( added );
						} else {
							++added;
						}
					}
					addedDirs.insert( rebased.begin(), rebased.end() );
				}
				if ( std::find( moved.begin(), moved.end(), path ) == moved.end() )
					moved.push_back( path );
				for ( const std::string& entry : moved )
					if ( registrationOfPath( entry ) >= 0 )
						model.insert( entry );
				// Moved in from the root, which is not watched recursively: its contents were
				// not reported.
				if ( oldRegistration == W )
					addedDirs.insert( path );
			}
		}
		std::set<std::string> real = snapshot();
		for ( const std::string& path : real )
			if ( !model.count( path ) ) {
				if ( lenient && under( path, addedDirs ) )
					model.insert( path );
				else
					errors.push_back( "missing from replay: " + path );
			}
		for ( const std::string& path : model )
			if ( !real.count( path ) )
				errors.push_back( "extra in replay: " + path );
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
			model = real;
			if ( failures >= 3 )
				break;
		}
	}
	printf( "seed %u: %d failing rounds of %d\n", seed, failures, rounds );
	removeTree( root );
	return failures ? 1 : 0;
}
