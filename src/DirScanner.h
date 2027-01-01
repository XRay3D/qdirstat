/*
 *   File name: DirScanner.h
 *   Summary:	Parallel directory reading for QDirStat
 *   License:	GPL V2 - See file LICENSE for details.
 */


#ifndef DirScanner_h
#define DirScanner_h

#include <sys/types.h>
#include <sys/stat.h>

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <QByteArray>
#include <QString>


namespace QDirStat
{
    /**
     * One entry of a directory: Its name and the result of lstat().
     **/
    struct DirScanEntry
    {
	QString	    name;
	struct stat statInfo;
	int	    error     = 0;	// errno of lstat() or 0 if OK
	int	    childId   = -1;	// see BtrfindReader::take()
	bool	    needLstat = false;	// statInfo is still missing
    };


    /**
     * The raw content of one directory, read by a DirScanner thread (or
     * synchronously with DirScan::read()).
     *
     * This deliberately does not have any reference to the DirTree or to any
     * DirInfo: Those belong to the main thread, and they may be deleted at any
     * time while the directory is still being read.
     **/
    class DirScan
    {
    public:

	enum Result
	{
	    ScanOk,
	    ScanPermissionDenied,
	    ScanError
	};

	DirScan( const QString & path ):
	    result( ScanOk ),
	    _path( path.toUtf8() ),
	    _state( Queued )
	    {}

	/**
	 * Read the directory in the current thread.
	 **/
	void read();

	//
	// Valid only after reading is finished
	//

	Result			  result;
	std::vector<DirScanEntry> entries;	// sorted by i-number


    private:

	friend class DirScanner;

	enum State { Queued, Reading, Done, Cancelled };

	const QByteArray _path;
	State		 _state;	// protected by DirScanner::_mutex
    };

    typedef std::shared_ptr<DirScan> DirScanPtr;


    /**
     * A pool of threads that read directories ahead of the main thread.
     *
     * Almost all the time of reading a directory tree is spent in the kernel
     * in lstat() and readdir(), and that scales very well with the number of
     * threads. The main thread only needs to build the DirTree from the
     * results. All decisions (exclude rules, mount points, cache files...)
     * remain in the main thread: The threads only ever read directories that
     * were explicitly requested with add().
     *
     * Directories are read in the order in which they were added.
     **/
    class DirScanner
    {
    public:

	DirScanner();

	/**
	 * Destructor. This waits for the threads to finish the directories
	 * they are currently reading.
	 **/
	~DirScanner();

	/**
	 * Limit the number of threads that read at the same time; 0 means no
	 * limit, i.e. use all threads of the pool.
	 **/
	void setThreadLimit( int limit );

	/**
	 * Return the thread limit to use for a block device like "/dev/sda1":
	 * Only one for rotational disks where parallel reading would only
	 * cause excessive seeking, 0 (no limit) for everything else.
	 **/
	static int threadLimitForDevice( const QString & device );

	/**
	 * Request reading a directory.
	 **/
	void add( const DirScanPtr & scan );

	/**
	 * Wait until 'scan' is finished, but not longer than 'millisec'.
	 * Return 'true' if it is finished, 'false' if not.
	 *
	 * If no thread has started reading it yet, it is read right here in
	 * the calling thread.
	 **/
	bool wait( const DirScanPtr & scan, int millisec );

	/**
	 * Notification that the caller took the content of 'scan' or that it
	 * is not interested in it anymore.
	 **/
	void release( const DirScanPtr & scan );


    private:

	void startThreads();
	bool canStartReading() const;
	void threadMain();

	std::mutex		 _mutex;
	std::condition_variable	 _workAvailable;
	std::condition_variable	 _scanDone;
	std::deque<DirScanPtr>	 _queue;
	std::vector<std::thread> _threads;
	size_t			 _pendingEntries; // read, but not yet released
	int			 _threadLimit;
	int			 _activeThreads;
	bool			 _stop;

	DirScanner( const DirScanner & ) = delete;
	DirScanner & operator=( const DirScanner & ) = delete;
    };

}	// namespace QDirStat


#endif // ifndef DirScanner_h
