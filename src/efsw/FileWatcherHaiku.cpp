#include <efsw/FileWatcherHaiku.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_HAIKU

namespace efsw {

// mInitOK stays false until the backend works.
FileWatcherHaiku::FileWatcherHaiku( FileWatcher* parent ) : FileWatcherImpl( parent ) {}

FileWatcherHaiku::~FileWatcherHaiku() {}

WatchID FileWatcherHaiku::addWatch( const std::string& directory, FileWatchListener*, bool,
									const std::vector<WatcherOption>& ) {
	return Errors::Log::createLastError( Errors::Unspecified, directory );
}

void FileWatcherHaiku::removeWatch( const std::string& ) {}

void FileWatcherHaiku::removeWatch( WatchID ) {}

void FileWatcherHaiku::watch() {}

void FileWatcherHaiku::handleAction( Watcher*, const std::string&, unsigned long,
									 const std::string& ) {}

std::vector<std::string> FileWatcherHaiku::directories() {
	return std::vector<std::string>();
}

bool FileWatcherHaiku::pathInWatches( const std::string& ) {
	return false;
}

} // namespace efsw

#endif
