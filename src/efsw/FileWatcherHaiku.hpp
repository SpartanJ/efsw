#ifndef EFSW_FILEWATCHERHAIKU_HPP
#define EFSW_FILEWATCHERHAIKU_HPP

#include <efsw/FileWatcherImpl.hpp>

#if EFSW_PLATFORM == EFSW_PLATFORM_HAIKU

namespace efsw {

/// Implementation for Haiku based on its node monitor.
/// Not functional yet: it never initializes, so that FileWatcher falls back to the generic
/// watcher.
/// @class FileWatcherHaiku
class FileWatcherHaiku : public FileWatcherImpl {
  public:
	FileWatcherHaiku( FileWatcher* parent );

	virtual ~FileWatcherHaiku();

	/// Add a directory watch
	/// On error returns WatchID with Error type.
	WatchID addWatch( const std::string& directory, FileWatchListener* watcher, bool recursive,
					  const std::vector<WatcherOption>& options ) override;

	/// Remove a directory watch. This is a brute force lazy search O(nlogn).
	void removeWatch( const std::string& directory ) override;

	/// Remove a directory watch. This is a map lookup O(logn).
	void removeWatch( WatchID watchid ) override;

	/// Updates the watcher. Must be called often.
	void watch() override;

	/// Handles the action
	void handleAction( Watcher* watch, const std::string& filename, unsigned long action,
					   const std::string& oldFilename = "" ) override;

	/// @return Returns a list of the directories that are being watched
	std::vector<std::string> directories() override;

  protected:
	bool pathInWatches( const std::string& path ) override;
};

} // namespace efsw

#endif

#endif
