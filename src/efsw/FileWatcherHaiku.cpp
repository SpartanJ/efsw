#include <efsw/FileWatcherHaiku.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_HAIKU

#include <Directory.h>
#include <Entry.h>
#include <Handler.h>
#include <Looper.h>
#include <Message.h>
#include <NodeMonitor.h>
#include <OS.h>
#include <Path.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mutex>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <efsw/Debug.hpp>
#include <efsw/FileSystem.hpp>
#include <efsw/Lock.hpp>
#include <efsw/WatcherGeneric.hpp>

namespace efsw {

struct FileWatcherHaiku::Message {
	enum Kind { Mark, PathMark, Created, Removed, Moved, Changed };

	Kind What;
	unsigned int Number;
	FileIdentity Node;
	/// Where it was created or removed, or where it was moved from.
	FileIdentity From;
	FileIdentity To;
	std::string FromName;
	std::string Name;

	bool operator==( const Message& other ) const {
		return What == other.What && Node == other.Node && From == other.From && To == other.To &&
			   FromName == other.FromName && Name == other.Name;
	}
};

struct FileWatcherHaiku::Monitor {
	/// The codes of what is written to the port besides the messages of the kernel.
	enum { MarkCode = 0x6566736d, PathMarkCode = 0x65667370, StopCode = 0x65667371 };

	/// Never runs: it only has the port where the kernel writes, which our thread reads. Running,
	/// it would let the messages sent by its own team overtake the ones waiting in the port.
	BLooper* Target;
	FileWatcherHaiku& Owner;
	port_id Port;
	std::unique_ptr<Thread> Reader;
	/// A volume is only released with everything else its target watches, so each has its own.
	std::map<Uint64, BHandler*> Volumes;
	std::mutex Lock;
	std::condition_variable Arrived;
	std::deque<Message> Messages;
	/// The files with a change queued after the last message of another kind: a second one would
	/// say nothing new. It bounds the queue while nobody reads it.
	std::unordered_set<FileIdentity, IdentityHash> QueuedChanges;
	Message LastEntryMessage;
	bool Stopped;

	Monitor( FileWatcherHaiku& owner ) :
		Target( NULL ), Owner( owner ), Port( -1 ), LastEntryMessage(), Stopped( false ) {
		// A looper names its port after itself, and that is the only way to it: the name must be
		// unique in the system.
		static std::atomic<unsigned int> count( 0 );
		thread_info thread;
		get_thread_info( find_thread( NULL ), &thread );
		const std::string name( "efsw monitor " + std::to_string( thread.team ) + "/" +
								std::to_string( ++count ) );
		// A large port: the kernel does not wait for room in it, nor tells what it drops.
		Target = new BLooper( name.c_str(), B_NORMAL_PRIORITY, 4096 );
		// Locked by its creator until it runs.
		Target->Unlock();
		Port = find_port( name.c_str() );
		if ( Port >= 0 ) {
			Reader.reset( new Thread( [this] { read(); } ) );
			Reader->launch();
		}
	}

	~Monitor() {
		while ( !Volumes.empty() )
			unwatchVolume( Volumes.begin()->first );
		stop_watching( Target );
		if ( Reader ) {
			write( StopCode, NULL, 0 );
			Reader.reset();
		}
		Target->Lock();
		// Deletes it.
		Target->Quit();
	}

	/// Waits while the port is full.
	bool write( int32 code, const void* data, size_t size ) {
		status_t status;
		do {
			status = write_port( Port, code, data, size );
		} while ( status == B_INTERRUPTED );
		return status == B_OK;
	}

	/// The reader thread. Quick, so that the port does not fill up.
	void read() {
		set_thread_priority( find_thread( NULL ), B_DISPLAY_PRIORITY );
		std::vector<char> buffer;
		for ( ;; ) {
			const ssize_t size = port_buffer_size( Port );
			if ( size == B_INTERRUPTED )
				continue;
			if ( size < 0 )
				return;
			buffer.resize( static_cast<size_t>( size ) + 1 );
			int32 code = 0;
			ssize_t read;
			do {
				read = read_port( Port, &code, buffer.data(), static_cast<size_t>( size ) );
			} while ( read == B_INTERRUPTED );
			if ( read < 0 || code == StopCode )
				return;
			Owner.messageRead();
			if ( code == MarkCode || code == PathMarkCode ) {
				Message message = Message();
				message.What = code == MarkCode ? Message::Mark : Message::PathMark;
				memcpy( &message.Number, buffer.data(), sizeof( message.Number ) );
				push( std::move( message ) );
				continue;
			}
			BMessage native;
			// Deprecated for one that takes the size, which older releases do not have.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
			const status_t status = native.Unflatten( buffer.data() );
#pragma GCC diagnostic pop
			if ( status == B_OK )
				receive( native );
		}
	}

	static FileIdentity identity( dev_t device, ino_t node ) {
		return FileIdentity( static_cast<Uint64>( device ), static_cast<Uint64>( node ) );
	}

	static node_ref reference( const FileIdentity& node ) {
		node_ref ref;
		ref.device = static_cast<dev_t>( node.first );
		ref.node = static_cast<ino_t>( node.second );
		return ref;
	}

	void push( Message&& message ) {
		std::lock_guard<std::mutex> lock( Lock );
		if ( message.What == Message::Changed ) {
			if ( !QueuedChanges.insert( message.Node ).second )
				return;
		} else if ( message.What == Message::PathMark ) {
			// May come between the copies of one message, which are still to be told.
		} else if ( message.What != Message::Mark ) {
			// One copy arrives for each node involved that is monitored: both directories of a
			// move, and the entry itself. The kernel sends them together. The same change cannot
			// happen twice in a row, without one that undoes it.
			if ( message == LastEntryMessage )
				return;
			LastEntryMessage = message;
			QueuedChanges.clear();
		} else {
			// Monitors change around a mark: what undid the last change may not be reported.
			LastEntryMessage = Message();
			QueuedChanges.clear();
		}
		Messages.push_back( std::move( message ) );
		Arrived.notify_one();
	}

	typedef std::chrono::steady_clock Clock;

	enum Result { Popped, TimedOut, Finished };

	/// @param deadline Until when to wait for a message; NULL to wait forever.
	Result pop( Message& message, const Clock::time_point* deadline ) {
		std::unique_lock<std::mutex> lock( Lock );
		auto ready = [this] { return Stopped || !Messages.empty(); };
		if ( NULL == deadline )
			Arrived.wait( lock, ready );
		else if ( !Arrived.wait_until( lock, *deadline, ready ) )
			return TimedOut;
		if ( Stopped )
			return Finished;
		message = std::move( Messages.front() );
		Messages.pop_front();
		// The changes queued before the last entry message are not in the set, but one after it
		// may have the same node: forgetting that only lets one more through.
		if ( message.What == Message::Changed )
			QueuedChanges.erase( message.Node );
		return Popped;
	}

	void stop() {
		std::lock_guard<std::mutex> lock( Lock );
		Stopped = true;
		Arrived.notify_all();
	}

	void receive( const BMessage& native ) {
		if ( native.what != B_NODE_MONITOR )
			return;
		Message message = Message();
		const dev_t device = native.GetInt32( "device", -1 );
		message.Node =
			identity( native.GetInt32( "node device", device ), native.GetInt64( "node", -1 ) );
		message.Name = native.GetString( "name", "" );
		switch ( native.GetInt32( "opcode", 0 ) ) {
			case B_ENTRY_CREATED:
			case B_ENTRY_REMOVED:
				message.What = native.GetInt32( "opcode", 0 ) == B_ENTRY_CREATED ? Message::Created
																				 : Message::Removed;
				message.From = identity( device, native.GetInt64( "directory", -1 ) );
				break;
			case B_ENTRY_MOVED:
				message.What = Message::Moved;
				message.From = identity( device, native.GetInt64( "from directory", -1 ) );
				message.To = identity( device, native.GetInt64( "to directory", -1 ) );
				message.FromName = native.GetString( "from name", "" );
				break;
			case B_STAT_CHANGED:
				// Only what a write changes: not the permissions, nor the time of access.
				if ( !( native.GetInt32( "fields", 0 ) &
						( B_STAT_SIZE | B_STAT_MODIFICATION_TIME | B_STAT_INTERIM_UPDATE ) ) )
					return;
				message.What = Message::Changed;
				break;
			default:
				return;
		}
		push( std::move( message ) );
	}

	/// Queues a mark behind every message received so far. The system sends its messages from a
	/// thread of its own: one of a change made just before may still come after the mark.
	bool mark( unsigned int number, int32 code = MarkCode ) {
		return write( code, &number, sizeof( number ) );
	}

	/// Retries once with the largest limit of monitors allowed, when they run out.
	template <typename Watch> static status_t withinLimit( Watch watch ) {
		status_t status = watch();
		if ( status == B_NO_MEMORY ) {
			struct rlimit limit;
			if ( getrlimit( RLIMIT_NOVMON, &limit ) == 0 && limit.rlim_cur < limit.rlim_max ) {
				limit.rlim_cur = limit.rlim_max;
				if ( setrlimit( RLIMIT_NOVMON, &limit ) == 0 )
					status = watch();
			}
		}
		if ( status != B_OK )
			efDEBUG( "Error watching a node: %s\n", strerror( status ) );
		return status;
	}

	bool watchDirectory( const FileIdentity& node ) {
		const node_ref ref( reference( node ) );
		// Its own name too: the parent of a root is not monitored, and a deleted directory must
		// be left before its node number is used again.
		return B_OK == withinLimit( [&] {
				   return watch_node( &ref, B_WATCH_DIRECTORY | B_WATCH_NAME, Target );
			   } );
	}

	void unwatchDirectory( const FileIdentity& node ) {
		const node_ref ref( reference( node ) );
		watch_node( &ref, B_STOP_WATCHING, Target );
	}

	bool watchVolume( Uint64 device ) {
		BHandler* handler = new BHandler( "efsw volume monitor" );
		Target->Lock();
		Target->AddHandler( handler );
		Target->Unlock();
		Volumes[device] = handler;
		if ( B_OK == withinLimit( [&] {
				 return watch_volume( static_cast<dev_t>( device ),
									  B_WATCH_STAT | B_WATCH_INTERIM_STAT, handler, Target );
			 } ) )
			return true;
		unwatchVolume( device );
		return false;
	}

	void unwatchVolume( Uint64 device ) {
		BHandler* handler = Volumes[device];
		Volumes.erase( device );
		stop_watching( handler, Target );
		Target->Lock();
		Target->RemoveHandler( handler );
		Target->Unlock();
		delete handler;
	}
};

/// @return Whether a directory could not be opened because it is not there anymore. It is busy
/// while it is being deleted, and only then.
static bool isGone( status_t status ) {
	return status == B_BUSY || status == B_BAD_DATA || status == B_BAD_VALUE ||
		   status == B_ENTRY_NOT_FOUND;
}

/// One that cannot be opened, as without file descriptors left, is a directory too: a file is
/// always told apart.
static bool isDirectoryNode( const FileIdentity& node ) {
	const node_ref ref = { static_cast<dev_t>( node.first ), static_cast<ino_t>( node.second ) };
	const status_t status = BDirectory( &ref ).InitCheck();
	return status != B_NOT_A_DIRECTORY && !isGone( status );
}

/// @return Where a directory is now, with a final separator; empty if that cannot be told.
static std::string currentPath( const FileIdentity& node ) {
	const node_ref ref = { static_cast<dev_t>( node.first ), static_cast<ino_t>( node.second ) };
	BEntry entry;
	BPath path;
	if ( BDirectory( &ref ).GetEntry( &entry ) != B_OK || entry.GetPath( &path ) != B_OK )
		return "";
	std::string result( path.Path() );
	FileSystem::dirAddSlashAtEnd( result );
	return result;
}

std::string FileWatcherHaiku::Directory::path() const {
	if ( NULL == Parent )
		return FixedPath;
	std::vector<const Directory*> chain;
	const Directory* top = this;
	for ( ; NULL != top->Parent; top = top->Parent )
		chain.push_back( top );
	std::string result( top->FixedPath );
	for ( auto it = chain.rbegin(); it != chain.rend(); ++it )
		result += ( *it )->Name + "/";
	return result;
}

FileWatcherHaiku::FileWatcherHaiku( FileWatcher* parent, unsigned int pollingFreq ) :
	FileWatcherImpl( parent ),
	mMonitor( new Monitor( *this ) ),
	mLastWatchID( 0 ),
	mLastMark( 0 ),
	mCurrentMark( 0 ),
	mPollingFreq( pollingFreq ),
	mPathsChanged( false ) {
	mInitOK = mMonitor->Port >= 0;
}

FileWatcherHaiku::~FileWatcherHaiku() {
	mInitOK = false;
	mMonitor->stop();
	// Do not hold mInitLock while joining: a callback may still need it.
	mThread.reset();

	Lock lock( mInitLock );
	while ( !mRegistrations.empty() )
		removeRegistration( mRegistrations.begin()->second );
	mMonitor.reset();
}

WatchID FileWatcherHaiku::addWatch( const std::string& directory, FileWatchListener* watcher,
									bool recursive, const std::vector<WatcherOption>& options ) {
	if ( !mInitOK )
		return Errors::Log::createLastError( Errors::Unspecified, directory );
	Lock lock( mInitLock );

	std::string dir( directory );
	FileSystem::dirAddSlashAtEnd( dir );
	FileInfo info( dir );
	if ( !info.isDirectory() )
		return Errors::Log::createLastError( Errors::FileNotFound, dir );
	if ( !info.isReadable() )
		return Errors::Log::createLastError( Errors::FileNotReadable, dir );

	std::string curPath;
	const std::string link( FileSystem::getLinkRealPath( dir, curPath ) );
	if ( "" != link ) {
		if ( !linkAllowed( curPath, link ) )
			return Errors::Log::createLastError( Errors::FileOutOfScope, dir );
		dir = link;
	}

	const Errors::Error conflict = getWatchConflict( dir, recursive );
	if ( Errors::NoError != conflict )
		return Errors::Log::createLastError( conflict, directory );

	RegistrationPtr registration( new Registration() );
	registration->ID = ++mLastWatchID;
	registration->Listener = watcher;
	registration->Recursive = recursive;
	registration->CrossDirectoryMoves =
		getOptionValue( options, Options::ReportCrossDirectoryMoves, 0 ) != 0;
	registration->Removed = false;
	registration->HasLinks = false;
	registration->Root = NULL;
	registration->PollingOwner.reset( new Watcher( registration->ID, dir, watcher, recursive ) );
	registration->Since = ++mLastMark;
	mRegistrations[registration->ID] = registration;
	// Messages about the same directory may be queued since another registration had it.
	if ( !mMonitor->mark( registration->Since ) ) {
		removeRegistration( registration );
		return Errors::Log::createLastError( Errors::WatcherFailed, dir );
	}

	cover( registration.get(), info.identity(), NULL, "", dir );

	Lock pathsLock( mRootPathsLock );
	mRootPaths[registration->ID] = registration->Root->FixedPath;
	return registration->ID;
}

Errors::Error FileWatcherHaiku::getWatchConflict( const std::string& directory,
												  bool recursive ) const {
	auto resolved = []( const std::string& path ) {
		std::string real( FileSystem::getRealPath( path ) );
		if ( real.empty() )
			real = path;
		FileSystem::dirAddSlashAtEnd( real );
		return real;
	};
	auto startsWith = []( const std::string& path, const std::string& parent ) {
		return path.compare( 0, parent.size(), parent ) == 0;
	};

	const std::string added( resolved( directory ) );
	for ( const auto& entry : mRegistrations ) {
		// A deleted root does not occupy its path anymore.
		if ( NULL == entry.second->Root ||
			 ( !entry.second->Root->Monitored && !mPolled.count( entry.second->Root ) ) )
			continue;
		const std::string existing( resolved( entry.second->Root->FixedPath ) );
		if ( existing == added )
			return Errors::FileRepeated;
		if ( ( entry.second->Recursive && startsWith( added, existing ) ) ||
			 ( recursive && startsWith( existing, added ) ) )
			return Errors::FileOverlapping;
	}
	return Errors::NoError;
}

void FileWatcherHaiku::removeWatch( const std::string& directory ) {
	if ( !mInitOK )
		return;
	Lock lock( mInitLock );
	std::string dir( directory );
	FileSystem::dirAddSlashAtEnd( dir );
	for ( const auto& entry : mRegistrations ) {
		if ( NULL != entry.second->Root && entry.second->Root->FixedPath == dir ) {
			removeRegistration( RegistrationPtr( entry.second ) );
			return;
		}
	}
	// One that was moved is also known by the path it was added with.
	for ( const auto& entry : mRegistrations ) {
		if ( entry.second->PollingOwner->Directory == dir ) {
			removeRegistration( RegistrationPtr( entry.second ) );
			return;
		}
	}
}

void FileWatcherHaiku::removeWatch( WatchID watchid ) {
	if ( !mInitOK )
		return;
	Lock lock( mInitLock );
	auto found = mRegistrations.find( watchid );
	if ( found != mRegistrations.end() )
		removeRegistration( RegistrationPtr( found->second ) );
}

void FileWatcherHaiku::removeRegistration( const RegistrationPtr& registration ) {
	const RegistrationPtr keep( registration );
	keep->Removed = true;
	keep->Root = NULL;
	sweep( keep.get() );
	mRegistrations.erase( keep->ID );
	Lock lock( mRootPathsLock );
	mRootPaths.erase( keep->ID );
}

void FileWatcherHaiku::watch() {
	if ( mInitOK && !mThread ) {
		mThread.reset( new Thread( [this] { run(); } ) );
		mThread->launch();
	}
}

void FileWatcherHaiku::handleAction( Watcher*, const std::string&, unsigned long,
									 const std::string& ) {}

std::vector<std::string> FileWatcherHaiku::directories() {
	Lock lock( mRootPathsLock );
	std::vector<std::string> paths;
	paths.reserve( mRootPaths.size() );
	for ( const auto& entry : mRootPaths )
		paths.push_back( entry.second );
	return paths;
}

bool FileWatcherHaiku::pathInWatches( const std::string& path ) {
	Lock lock( mRootPathsLock );
	for ( const auto& entry : mRootPaths )
		if ( entry.second == path )
			return true;
	return false;
}

void FileWatcherHaiku::run() {
	typedef Monitor::Clock Clock;
	const std::chrono::milliseconds interval( mPollingFreq );
	Clock::time_point nextPoll;
	bool polling = false;
	Message message = Message();
	for ( ;; ) {
		const Monitor::Result result = mMonitor->pop( message, polling ? &nextPoll : NULL );
		if ( result == Monitor::Finished )
			return;
		// A registration added meanwhile is complete once its mark gets the lock: whether there is
		// something to poll is known then.
		Lock lock( mInitLock );
		if ( result == Monitor::Popped )
			process( message );
		if ( polling && Clock::now() >= nextPoll ) {
			poll();
			nextPoll = Clock::now() + interval;
		}
		if ( !polling )
			nextPoll = Clock::now() + interval;
		polling = !mPolled.empty();
	}
}

void FileWatcherHaiku::poll() {
	// A callback can remove registrations while this pass is scanning them.
	std::vector<Watcher*>& scanned = mRetiring.beginPass();
	for ( Directory* directory : mPolled ) {
		// Moved, and the message that says so is still queued: another directory may have its
		// path, and is not to be compared with it. One without parent does not get such messages.
		if ( NULL != directory->Parent &&
			 FileInfo( directory->path() ).identity() != directory->Node )
			continue;
		if ( NULL == directory->Fallback )
			createFallback( directory );
		// Not created if another directory took its path since the check above.
		if ( NULL != directory->Fallback )
			scanned.push_back( directory->Fallback );
	}
	for ( Watcher* watch : scanned )
		if ( mInitOK && !watch->Retired )
			watch->watch();
	mRetiring.endPass();
}

void FileWatcherHaiku::createFallback( Directory* directory ) {
	const Registration* registration = directory->Owner;
	const std::string path( directory->path() );
	const FileInfo info( path );
	// If nothing is there, what it holds is reported as added once it is found.
	if ( NULL != directory->Parent && info.isDirectory() && info.identity() != directory->Node )
		return;
	directory->Fallback = new WatcherGeneric( registration->ID, path, registration->Listener, this,
											  registration->Recursive );
	directory->Fallback->SharedActionOwner =
		NULL != directory->Parent ? registration->PollingOwner.get() : NULL;
}

void FileWatcherHaiku::relocateFallbacks() {
	mPathsChanged = false;
	for ( Directory* directory : mPolled ) {
		if ( NULL == directory->Fallback )
			continue;
		directory->Fallback->SharedActionOwner =
			NULL != directory->Parent ? directory->Owner->PollingOwner.get() : NULL;
		const std::string path( directory->path() );
		if ( directory->Fallback->Directory != path )
			directory->Fallback->moveDirectory( path );
	}
}

void FileWatcherHaiku::process( const Message& message ) {
	std::vector<Notification> notifications;
	switch ( message.What ) {
		case Message::Mark:
		case Message::PathMark:
			mCurrentMark = message.Number;
			break;
		case Message::Created:
			created( message, notifications );
			break;
		case Message::Removed:
			removed( message, notifications );
			break;
		case Message::Moved:
			moved( message, notifications );
			break;
		case Message::Changed:
			changed( message, notifications );
			break;
	}
	if ( mPathsChanged )
		relocateFallbacks();
	notify( notifications );
}

void FileWatcherHaiku::notify( const std::vector<Notification>& notifications ) {
	// A listener may add and remove registrations: only those it does not remove are notified.
	for ( const Notification& notification : notifications ) {
		if ( mInitOK && !notification.Target->Removed )
			notification.Target->Listener->handleFileAction(
				notification.Target->ID, notification.Directory, notification.Filename,
				notification.What, notification.OldFilename );
	}
	std::vector<RegistrationPtr> missed;
	missed.swap( mMissed );
	for ( const RegistrationPtr& registration : missed ) {
		if ( mInitOK && !registration->Removed )
			registration->Listener->handleMissedFileActions( registration->ID,
															 registration->Root->path() );
	}
}

void FileWatcherHaiku::missed( const Directory* directory ) {
	efDEBUG( "Could not read %s\n", directory->path().c_str() );
	const RegistrationPtr registration( pointerTo( directory->Owner ) );
	if ( std::find( mMissed.begin(), mMissed.end(), registration ) == mMissed.end() )
		mMissed.push_back( registration );
}

FileWatcherHaiku::RegistrationPtr
FileWatcherHaiku::pointerTo( const Registration* registration ) const {
	return mRegistrations.find( registration->ID )->second;
}

std::vector<FileWatcherHaiku::Directory*>
FileWatcherHaiku::covering( const FileIdentity& node ) const {
	std::vector<Directory*> result;
	auto found = mByNode.find( node );
	if ( found != mByNode.end() ) {
		for ( Directory* directory : found->second )
			// Unsigned difference: right also after the numbers wrap.
			if ( static_cast<int>( mCurrentMark - directory->Owner->Since ) >= 0 )
				result.push_back( directory );
	}
	return result;
}

void FileWatcherHaiku::created( const Message& message, std::vector<Notification>& notifications ) {
	const std::vector<Directory*> parents( covering( message.From ) );
	if ( parents.empty() )
		return;
	const bool directory = isDirectoryNode( message.Node );
	for ( Directory* parent : parents ) {
		// Covered before it is notified: the listener may react by creating files in it.
		setEntry( parent, message.Name, message.Node, directory, !directory, NULL );
		notifications.push_back( Notification{ pointerTo( parent->Owner ), parent->path(),
											   message.Name, Actions::Add, "" } );
	}
}

void FileWatcherHaiku::removed( const Message& message, std::vector<Notification>& notifications ) {
	// Notified by its path before the change.
	const std::vector<Directory*> parents( covering( message.From ) );
	for ( Directory* parent : parents )
		notifications.push_back( Notification{ pointerTo( parent->Owner ), parent->path(),
											   message.Name, Actions::Delete, "" } );
	// One directory per registration at most: releasing an entry cannot uncover another of these.
	for ( Directory* parent : parents ) {
		Entry entry;
		if ( takeEntry( parent, message.Name, message.Node, entry ) )
			release( parent, entry );
	}
	// A root, or the target of a link: its node number may be used again.
	auto deleted = mByNode.find( message.Node );
	if ( deleted != mByNode.end() ) {
		const std::vector<Directory*> directories( deleted->second );
		for ( Directory* directory : directories )
			if ( NULL == directory->Parent )
				stopMonitoring( directory );
	}
}

void FileWatcherHaiku::moved( const Message& message, std::vector<Notification>& notifications ) {
	const std::vector<Directory*> sources( covering( message.From ) );
	const std::vector<Directory*> destinations( covering( message.To ) );

	// Every registration that covers the destination completes the move of one source at most, its
	// own first. Between registrations, both must have opted in, and nothing in it may be polled:
	// the changes that the next scan would report are not known to the destination, and a Moved
	// would tell that it arrived as it was last reported.
	std::vector<bool> polled;
	for ( const Directory* source : sources )
		polled.push_back( holdsPolled( source, message.FromName ) );
	const size_t none = destinations.size();
	std::vector<size_t> destinationOf( sources.size(), none );
	std::vector<size_t> sourceOf( destinations.size(), sources.size() );
	for ( int pass = 0; pass < 2; ++pass ) {
		for ( size_t s = 0; s < sources.size(); ++s ) {
			for ( size_t d = 0; d < destinations.size() && destinationOf[s] == none; ++d ) {
				const Registration* from = sources[s]->Owner;
				const Registration* to = destinations[d]->Owner;
				if ( sourceOf[d] != sources.size() || ( pass == 0 ) != ( from == to ) ||
					 ( from != to && polled[s] ) ||
					 ( sources[s] != destinations[d] &&
					   !( from->CrossDirectoryMoves && to->CrossDirectoryMoves ) ) )
					continue;
				destinationOf[s] = d;
				sourceOf[d] = s;
			}
		}
	}

	std::vector<std::string> oldDirectories;
	for ( size_t s = 0; s < sources.size(); ++s ) {
		oldDirectories.push_back( sources[s]->path() );
		if ( destinationOf[s] == none )
			notifications.push_back( Notification{ pointerTo( sources[s]->Owner ),
												   oldDirectories[s], message.FromName,
												   Actions::Delete, "" } );
	}

	std::vector<std::pair<Directory*, Entry>> left;
	bool directory = false;
	for ( Directory* source : sources ) {
		Entry entry;
		if ( takeEntry( source, message.FromName, message.Node, entry ) ) {
			left.push_back( std::make_pair( source, entry ) );
			directory = directory || entry.IsDirectory;
		}
	}
	// One that is deleted by now is still known as a directory where it was.
	directory = directory || isDirectoryNode( message.Node );
	std::vector<Directory*> relocated;
	if ( directory && !sources.empty() && !destinations.empty() )
		moveFixedPaths( oldDirectories[0] + message.FromName + "/",
						destinations[0]->path() + message.Name + "/", relocated );
	else if ( directory )
		findFixedPaths( message.Name, relocated );

	// The destinations first: what a source also covers stays monitored meanwhile.
	for ( size_t d = 0; d < destinations.size(); ++d ) {
		Directory* destination = destinations[d];
		// Followed links keep the target they have, unless they are found to lead elsewhere below.
		const Entry* link = NULL;
		for ( const auto& pair : left )
			if ( pair.first->Owner == destination->Owner && !directory &&
				 NULL != pair.second.Covered )
				link = &pair.second;
		setEntry( destination, message.Name, message.Node, directory, !directory && !link, NULL );
		if ( NULL != link ) {
			Entry& entry = destination->Entries[message.Name];
			entry.Covered = link->Covered;
			entry.RelativeLink = link->RelativeLink;
		}

		std::string oldName;
		if ( sourceOf[d] != sources.size() )
			oldName = sources[sourceOf[d]] == destination
						  ? message.FromName
						  : oldDirectories[sourceOf[d]] + message.FromName;
		notifications.push_back( Notification{
			pointerTo( destination->Owner ), destination->path(), message.Name,
			sourceOf[d] == sources.size() ? Actions::Add : Actions::Moved, oldName } );
	}
	std::vector<Registration*> owners;
	for ( const Directory* destination : destinations )
		owners.push_back( destination->Owner );
	std::vector<Registration*> relocatedOwners;
	for ( const Directory* fixed : relocated )
		relocatedOwners.push_back( fixed->Owner );
	for ( const auto& pair : left )
		release( pair.first, pair.second );

	// Relative links lead elsewhere from another place. Following them again may release others.
	for ( size_t d = 0; d < destinations.size(); ++d ) {
		if ( !owners[d]->All.count( destinations[d] ) )
			continue;
		auto entry = destinations[d]->Entries.find( message.Name );
		if ( entry == destinations[d]->Entries.end() || entry->second.Node != message.Node )
			continue;
		if ( !directory )
			followAgain( owners[d], LinkEntries( 1, FileEntry( destinations[d], message.Name ) ) );
		else if ( NULL != entry->second.Covered )
			followAgain( owners[d], relativeLinksBelow( entry->second.Covered ) );
	}
	for ( size_t f = 0; f < relocated.size(); ++f )
		if ( relocatedOwners[f]->All.count( relocated[f] ) )
			followAgain( relocatedOwners[f], relativeLinksBelow( relocated[f] ) );
}

FileWatcherHaiku::LinkEntries FileWatcherHaiku::relativeLinksBelow( Directory* directory ) const {
	LinkEntries links;
	if ( !mFileWatcher->followSymlinks() )
		return links;
	std::vector<Directory*> below( 1, directory );
	std::unordered_set<Directory*> reached( below.begin(), below.end() );
	for ( size_t i = 0; i < below.size(); ++i ) {
		for ( const auto& child : below[i]->Entries ) {
			if ( child.second.RelativeLink )
				links.push_back( FileEntry( below[i], child.first ) );
			else if ( child.second.IsDirectory && NULL != child.second.Covered &&
					  reached.insert( child.second.Covered ).second )
				below.push_back( child.second.Covered );
		}
	}
	return links;
}

void FileWatcherHaiku::followAgain( Registration* registration, const LinkEntries& links ) {
	bool left = false;
	for ( const FileEntry& link : links ) {
		// Listing the target of another one can release a directory.
		if ( !registration->All.count( link.first ) )
			continue;
		auto found = link.first->Entries.find( link.second );
		if ( found == link.first->Entries.end() || !found->second.RelativeLink )
			continue;
		Entry& entry = found->second;
		const std::string path( link.first->path() + link.second );
		// Moved again or deleted: the message that says so is queued.
		if ( FileInfo( path, true ).identity() != entry.Node )
			continue;
		if ( NULL != entry.Covered ) {
			if ( FileInfo( path ).identity() == entry.Covered->Node )
				continue;
			entry.Covered = NULL;
			left = true;
		}
		follow( link.first, link.second, entry, NULL );
	}
	if ( left )
		sweep( registration );
}

bool FileWatcherHaiku::holdsPolled( const Directory* directory, const std::string& name ) const {
	if ( mPolled.empty() )
		return false;
	auto entry = directory->Entries.find( name );
	if ( entry == directory->Entries.end() || !entry->second.IsDirectory ||
		 NULL == entry->second.Covered )
		return false;
	for ( const Directory* polled : mPolled )
		for ( const Directory* up = polled; NULL != up; up = up->Parent )
			if ( up == entry->second.Covered )
				return true;
	return false;
}

void FileWatcherHaiku::changed( const Message& message, std::vector<Notification>& notifications ) {
	auto found = mFiles.find( message.Node );
	if ( found == mFiles.end() )
		return;
	for ( const FileEntry& entry : found->second ) {
		const Registration* registration = entry.first->Owner;
		if ( static_cast<int>( mCurrentMark - registration->Since ) >= 0 )
			notifications.push_back( Notification{ pointerTo( registration ), entry.first->path(),
												   entry.second, Actions::Modified, "" } );
	}
}

FileWatcherHaiku::Directory* FileWatcherHaiku::cover( Registration* registration,
													  const FileIdentity& node, Directory* parent,
													  const std::string& name,
													  const std::string& fixedPath ) {
	Directory* directory = monitor( registration, node, parent, name, fixedPath );
	if ( NULL == parent && NULL == registration->Root )
		registration->Root = directory;
	listTree( directory );
	return directory;
}

FileWatcherHaiku::Directory* FileWatcherHaiku::monitor( Registration* registration,
														const FileIdentity& node, Directory* parent,
														const std::string& name,
														const std::string& fixedPath ) {
	bool monitored = mByNode.find( node ) != mByNode.end();
	if ( !monitored ) {
		const bool newVolume = mVolumes.find( node.first ) == mVolumes.end();
		if ( !newVolume || mMonitor->watchVolume( node.first ) ) {
			monitored = mMonitor->watchDirectory( node );
			if ( monitored )
				++mVolumes[node.first];
			else if ( newVolume )
				mMonitor->unwatchVolume( node.first );
		}
	}

	Directory* directory = new Directory();
	directory->Owner = registration;
	directory->Node = node;
	directory->Parent = parent;
	directory->Name = name;
	directory->FixedPath = fixedPath;
	directory->Since = registration->Since;
	directory->Monitored = monitored;
	directory->Fallback = NULL;
	registration->ByNode[node] = directory;
	registration->All.insert( directory );
	if ( monitored ) {
		mByNode[node].push_back( directory );
	} else {
		efDEBUG( "Using a generic watcher for %s\n", directory->path().c_str() );
		mPolled.insert( directory );
		createFallback( directory );
	}
	return directory;
}

void FileWatcherHaiku::listTree( Directory* directory ) {
	std::vector<Directory*> pending( 1, directory );
	while ( !pending.empty() ) {
		Directory* next = pending.back();
		pending.pop_back();
		list( next, pending );
	}
}

void FileWatcherHaiku::list( Directory* directory, std::vector<Directory*>& pending ) {
	// The generic watch lists what it polls.
	if ( !directory->Monitored )
		return;
	const node_ref ref( Monitor::reference( directory->Node ) );
	BDirectory native( &ref );
	if ( native.InitCheck() != B_OK ) {
		// If it is gone already, the message that says so is queued.
		if ( !isGone( native.InitCheck() ) )
			missed( directory );
		return;
	}
	const int fd = native.Dup();
	DIR* stream = fd < 0 ? NULL : fdopendir( fd );
	if ( NULL == stream ) {
		if ( fd >= 0 )
			close( fd );
		missed( directory );
		return;
	}
	rewinddir( stream );
	for ( ;; ) {
		errno = 0;
		struct dirent* entry = readdir( stream );
		if ( NULL == entry ) {
			if ( errno != 0 && !isGone( errno ) )
				missed( directory );
			break;
		}
		const std::string name( entry->d_name );
		struct stat info;
		if ( name == "." || name == ".." )
			continue;
		if ( fstatat( dirfd( stream ), entry->d_name, &info, AT_SYMLINK_NOFOLLOW ) != 0 ) {
			if ( !isGone( errno ) )
				missed( directory );
			continue;
		}
		setEntry( directory, name, Monitor::identity( info.st_dev, info.st_ino ),
				  S_ISDIR( info.st_mode ), S_ISLNK( info.st_mode ), &pending );
	}
	closedir( stream );
}

void FileWatcherHaiku::setEntry( Directory* directory, const std::string& name,
								 const FileIdentity& node, bool isDirectory, bool isLink,
								 std::vector<Directory*>* pending ) {
	Registration* registration = directory->Owner;
	auto existing = directory->Entries.find( name );
	if ( existing != directory->Entries.end() ) {
		// Listed already, by the time its message is handled.
		if ( existing->second.Node == node && existing->second.IsDirectory == isDirectory &&
			 ( NULL != existing->second.Covered || !registration->Recursive || !isDirectory ) )
			return;
		const Entry replaced( existing->second );
		Entry taken;
		takeEntry( directory, name, replaced.Node, taken );
		release( directory, taken );
	}

	Entry& entry = directory->Entries[name];
	entry.Node = node;
	entry.IsDirectory = isDirectory;
	entry.RelativeLink = false;
	entry.Covered = NULL;
	if ( !isDirectory )
		mFiles[node].push_back( FileEntry( directory, name ) );
	if ( !registration->Recursive )
		return;

	if ( !isDirectory ) {
		if ( isLink )
			follow( directory, name, entry, pending );
		return;
	}

	auto covered = registration->ByNode.find( node );
	if ( covered != registration->ByNode.end() ) {
		// A listing is ahead of the messages: one of them will bring the directory here, from
		// where the messages so far left it.
		if ( NULL == pending || NULL == covered->second->Parent ) {
			if ( attach( covered->second, directory, name ) )
				entry.Covered = covered->second;
		}
		return;
	}
	if ( node.first != directory->Node.first && FileSystem::isRemoteFS( directory->path() + name ) )
		return;
	Directory* added = monitor( registration, node, directory, name, "" );
	entry.Covered = added;
	if ( NULL != pending )
		pending->push_back( added );
	else
		listTree( added );
}

unsigned int FileWatcherHaiku::markPath() {
	mMonitor->mark( ++mLastMark, Monitor::PathMarkCode );
	return mLastMark;
}

void FileWatcherHaiku::follow( Directory* directory, const std::string& name, Entry& entry,
							   std::vector<Directory*>* pending ) {
	if ( !mFileWatcher->followSymlinks() )
		return;
	const std::string path( directory->path() + name );
	char first;
	entry.RelativeLink = readlink( path.c_str(), &first, 1 ) == 1 && first != '/';
	std::string curPath;
	const std::string target( FileSystem::getLinkRealPath( path, curPath ) );
	if ( target.empty() || !linkAllowed( curPath, target ) || pathInWatches( target ) )
		return;
	const FileInfo info( target );
	if ( !info.isDirectory() || !info.isReadable() || FileSystem::isRemoteFS( target ) )
		return;

	Registration* registration = directory->Owner;
	registration->HasLinks = true;
	auto covered = registration->ByNode.find( info.identity() );
	if ( covered != registration->ByNode.end() ) {
		entry.Covered = covered->second;
		return;
	}
	Directory* added = monitor( registration, info.identity(), NULL, "", target );
	added->Since = markPath();
	entry.Covered = added;
	if ( NULL != pending )
		pending->push_back( added );
	else
		listTree( added );
}

bool FileWatcherHaiku::attach( Directory* child, Directory* parent, const std::string& name ) {
	if ( child == child->Owner->Root )
		return true;
	// A listing can be ahead of the messages, and have the new parent below its child.
	for ( const Directory* up = parent; NULL != up; up = up->Parent )
		if ( up == child )
			return false;
	if ( NULL != child->Parent && ( child->Parent != parent || child->Name != name ) ) {
		auto old = child->Parent->Entries.find( child->Name );
		if ( old != child->Parent->Entries.end() && old->second.IsDirectory &&
			 old->second.Covered == child )
			old->second.Covered = NULL;
	}
	child->Parent = parent;
	child->Name = name;
	child->FixedPath.clear();
	mPathsChanged = !mPolled.empty();
	return true;
}

bool FileWatcherHaiku::takeEntry( Directory* directory, const std::string& name,
								  const FileIdentity& node, Entry& entry ) {
	auto found = directory->Entries.find( name );
	// A listing can be ahead of the messages, and have another entry with this name.
	if ( found == directory->Entries.end() || found->second.Node != node )
		return false;
	entry = found->second;
	directory->Entries.erase( found );
	if ( !entry.IsDirectory )
		forgetFile( node, directory, name );
	return true;
}

void FileWatcherHaiku::forgetFile( const FileIdentity& node, Directory* directory,
								   const std::string& name ) {
	auto found = mFiles.find( node );
	if ( found == mFiles.end() )
		return;
	std::vector<FileEntry>& entries = found->second;
	entries.erase( std::remove( entries.begin(), entries.end(), FileEntry( directory, name ) ),
				   entries.end() );
	if ( entries.empty() )
		mFiles.erase( found );
}

void FileWatcherHaiku::release( Directory* directory, const Entry& entry ) {
	Registration* registration = directory->Owner;
	if ( NULL == entry.Covered || entry.Covered == registration->Root )
		return;
	if ( registration->HasLinks ) {
		sweep( registration );
		return;
	}
	// Moved within the registration: it has another parent already.
	auto holder = entry.Covered->Parent->Entries.find( entry.Covered->Name );
	if ( holder != entry.Covered->Parent->Entries.end() && holder->second.Covered == entry.Covered )
		return;
	std::vector<Directory*> below( 1, entry.Covered );
	for ( size_t i = 0; i < below.size(); ++i )
		for ( const auto& child : below[i]->Entries )
			if ( NULL != child.second.Covered )
				below.push_back( child.second.Covered );
	for ( Directory* gone : below )
		destroy( gone );
}

void FileWatcherHaiku::sweep( Registration* registration ) {
	// Each directory reached, and the link it was reached through, for those that need a path.
	std::unordered_set<Directory*> reached;
	std::unordered_map<Directory*, std::string> links;
	std::vector<Directory*> pending;
	if ( NULL != registration->Root ) {
		reached.insert( registration->Root );
		pending.push_back( registration->Root );
	}
	while ( !pending.empty() ) {
		Directory* directory = pending.back();
		pending.pop_back();
		for ( const auto& child : directory->Entries ) {
			Directory* covered = child.second.Covered;
			if ( NULL == covered )
				continue;
			if ( !child.second.IsDirectory && NULL != covered->Parent )
				links.insert( std::make_pair( covered, directory->path() + child.first ) );
			if ( reached.insert( covered ).second )
				pending.push_back( covered );
		}
	}

	// Left its place, and only links reach it now: at the path they resolve to.
	std::vector<std::pair<Directory*, std::string>> detached;
	for ( Directory* directory : reached ) {
		if ( NULL == directory->Parent )
			continue;
		auto holder = directory->Parent->Entries.end();
		if ( reached.count( directory->Parent ) )
			holder = directory->Parent->Entries.find( directory->Name );
		if ( reached.count( directory->Parent ) && holder != directory->Parent->Entries.end() &&
			 holder->second.Covered == directory )
			continue;
		std::string path;
		auto link = links.find( directory );
		if ( link != links.end() )
			path = FileSystem::getRealPath( link->second );
		if ( path.empty() )
			path = directory->path();
		FileSystem::dirAddSlashAtEnd( path );
		detached.push_back( std::make_pair( directory, path ) );
	}
	for ( const auto& pair : detached ) {
		pair.first->Parent = NULL;
		pair.first->Name.clear();
		pair.first->FixedPath = pair.second;
		mPathsChanged = !mPolled.empty();
	}

	std::vector<Directory*> gone;
	for ( Directory* directory : registration->All )
		if ( !reached.count( directory ) )
			gone.push_back( directory );
	for ( Directory* directory : gone )
		destroy( directory );
}

void FileWatcherHaiku::destroy( Directory* directory ) {
	stopMonitoring( directory );
	if ( mPolled.erase( directory ) ) {
		directory->Owner->ByNode.erase( directory->Node );
		// Deleted later if this is one of its own callbacks.
		if ( NULL != directory->Fallback )
			mRetiring.release( directory->Fallback );
	}
	for ( const auto& entry : directory->Entries )
		if ( !entry.second.IsDirectory )
			forgetFile( entry.second.Node, directory, entry.first );
	directory->Owner->All.erase( directory );
	delete directory;
}

void FileWatcherHaiku::stopMonitoring( Directory* directory ) {
	if ( !directory->Monitored )
		return;
	directory->Monitored = false;
	directory->Owner->ByNode.erase( directory->Node );
	auto found = mByNode.find( directory->Node );
	std::vector<Directory*>& owners = found->second;
	owners.erase( std::remove( owners.begin(), owners.end(), directory ), owners.end() );
	if ( !owners.empty() )
		return;
	mByNode.erase( found );
	mMonitor->unwatchDirectory( directory->Node );
	auto volume = mVolumes.find( directory->Node.first );
	if ( --volume->second == 0 ) {
		mMonitor->unwatchVolume( volume->first );
		mVolumes.erase( volume );
	}
}

void FileWatcherHaiku::moveFixedPaths( const std::string& oldPath, const std::string& newPath,
									   std::vector<Directory*>& relocated ) {
	relocateFixed(
		[&]( const Directory* directory ) {
			return static_cast<int>( mCurrentMark - directory->Since ) >= 0 &&
						   directory->FixedPath.compare( 0, oldPath.size(), oldPath ) == 0
					   ? newPath + directory->FixedPath.substr( oldPath.size() )
					   : directory->FixedPath;
		},
		relocated );
}

void FileWatcherHaiku::findFixedPaths( const std::string& name,
									   std::vector<Directory*>& relocated ) {
	relocateFixed(
		[&]( const Directory* directory ) {
			if ( !directory->Monitored ||
				 FileInfo( directory->FixedPath ).identity() == directory->Node )
				return directory->FixedPath;
			// Renamed in place: spelled as it was, though it may be reached through a link.
			const std::string& path = directory->FixedPath;
			const std::string renamed( path.substr( 0, path.rfind( '/', path.size() - 2 ) + 1 ) +
									   name + "/" );
			if ( FileInfo( renamed ).identity() == directory->Node )
				return renamed;
			const std::string current( currentPath( directory->Node ) );
			return current.empty() ? path : current;
		},
		relocated );
}

void FileWatcherHaiku::relocateFixed( const std::function<std::string( const Directory* )>& locate,
									  std::vector<Directory*>& relocated ) {
	for ( const auto& entry : mRegistrations ) {
		Registration* registration = entry.second.get();
		auto relocate = [&]( Directory* directory ) {
			if ( NULL != directory->Parent )
				return;
			const std::string path( locate( directory ) );
			if ( path == directory->FixedPath )
				return;
			directory->FixedPath = path;
			relocated.push_back( directory );
			mPathsChanged = !mPolled.empty();
		};
		if ( registration->HasLinks ) {
			for ( Directory* directory : registration->All )
				relocate( directory );
		} else {
			relocate( registration->Root );
		}
		Lock lock( mRootPathsLock );
		mRootPaths[registration->ID] = registration->Root->FixedPath;
	}
}

} // namespace efsw

#endif
