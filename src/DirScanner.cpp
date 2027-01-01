/*
 *   File name: DirScanner.cpp
 *   Summary:	Parallel directory reading for QDirStat
 *   License:	GPL V2 - See file LICENSE for details.
 */


#include <dirent.h>	// opendir(), readdir()
#include <errno.h>
#include <fcntl.h>	// AT_ constants (fstatat() flags)
#include <string.h>	// strcmp()
#include <unistd.h>	// access()

#include <algorithm>
#include <chrono>

#include <QFile>
#include <QFileInfo>

#include "DirScanner.h"
#include "Logger.h"

// Stop reading ahead while there are more than this many directory entries
// that the main thread did not process yet. This limits the memory usage.
#define MAX_PENDING_ENTRIES	200000

// The threads spend much of their time waiting for the disk, so it makes sense
// to have more of them than CPU cores.
#define THREADS_PER_CORE	2
#define MIN_THREADS		4
#define MAX_THREADS		32

using namespace QDirStat;


void DirScan::read()
{
    // This may run in any thread: No logging, no access to any other objects.

    if ( access( _path.constData(), X_OK | R_OK ) != 0 )
    {
	result = ScanPermissionDenied;
	return;
    }

    DIR * diskDir = opendir( _path.constData() );

    if ( ! diskDir )
    {
	result = ScanError;
	return;
    }

    struct RawEntry
    {
	ino_t  ino;
	size_t nameOffset;
    };

    std::vector<RawEntry> rawEntries;
    std::vector<char>	  names;

    while ( struct dirent * entry = readdir( diskDir ) )
    {
	const char * name = entry->d_name;

	if ( strcmp( name, "." ) != 0 && strcmp( name, ".." ) != 0 )
	{
	    rawEntries.push_back( { entry->d_ino, names.size() } );
	    names.insert( names.end(), name, name + strlen( name ) + 1 );
	}
    }

    // Process the directory entries by i-number order. Most filesystems will
    // benefit from that since they store i-nodes sorted by i-number on disk,
    // so (at least with rotational disks) seek times are minimized by this
    // strategy.

    std::stable_sort( rawEntries.begin(), rawEntries.end(),
		      []( const RawEntry & a, const RawEntry & b )
			  { return a.ino < b.ino; } );

    int dirFd = dirfd( diskDir );
    int flags = AT_SYMLINK_NOFOLLOW;

#ifdef AT_NO_AUTOMOUNT
    flags |= AT_NO_AUTOMOUNT;
#endif

    entries.resize( rawEntries.size() );

    for ( size_t i = 0; i < rawEntries.size(); ++i )
    {
	const char *   rawName = names.data() + rawEntries[i].nameOffset;
	DirScanEntry & entry   = entries[i];

	// Using the name converted back from the QString, not the raw one: If
	// it is not valid UTF-8, nothing in this program can access that file,
	// so it needs to be reported as an error.

	entry.name  = QString::fromUtf8( rawName );
	entry.error = fstatat( dirFd, entry.name.toUtf8().constData(),
			       &entry.statInfo, flags ) == 0 ? 0 : errno;
    }

    closedir( diskDir );
}




DirScanner::DirScanner():
    _pendingEntries( 0 ),
    _threadLimit( 0 ),
    _activeThreads( 0 ),
    _stop( false )
{
    // NOP
}


DirScanner::~DirScanner()
{
    {
	std::lock_guard<std::mutex> lock( _mutex );
	_stop = true;
	_queue.clear();
    }

    _workAvailable.notify_all();

    for ( std::thread & thread : _threads )
	thread.join();
}


int DirScanner::threadLimitForDevice( const QString & device )
{
    if ( ! device.startsWith( "/dev/" ) )
	return 0;

    // Resolve symlinks like /dev/mapper/foo -> ../dm-0

    QString name   = QFileInfo( QFileInfo( device ).canonicalFilePath() ).fileName();
    QString sysDir = QFileInfo( "/sys/class/block/" + name ).canonicalFilePath();

    if ( name.isEmpty() || sysDir.isEmpty() )
	return 0;

    // A partition does not have a "queue" subdirectory, only the disk does,
    // and that is the partition's parent directory.

    foreach ( const QString & dir, QStringList() << sysDir << sysDir + "/.." )
    {
	QFile file( dir + "/queue/rotational" );

	if ( file.open( QIODevice::ReadOnly ) )
	    return file.readAll().trimmed() == "1" ? 1 : 0;
    }

    return 0;
}


void DirScanner::setThreadLimit( int limit )
{
    {
	std::lock_guard<std::mutex> lock( _mutex );
	_threadLimit = limit;
    }

    _workAvailable.notify_all();
}


bool DirScanner::canStartReading() const
{
    return ! _queue.empty() &&
	_pendingEntries <= MAX_PENDING_ENTRIES &&
	( _threadLimit <= 0 || _activeThreads < _threadLimit );
}


void DirScanner::startThreads()
{
    int count = THREADS_PER_CORE * (int) std::thread::hardware_concurrency();
    count = qBound( MIN_THREADS, count, MAX_THREADS );
    logInfo() << "Starting " << count << " threads to read directories" << endl;

    for ( int i = 0; i < count; ++i )
	_threads.emplace_back( [this]() { threadMain(); } );
}


void DirScanner::add( const DirScanPtr & scan )
{
    if ( _threads.empty() )
	startThreads();

    {
	std::lock_guard<std::mutex> lock( _mutex );
	_queue.push_back( scan );
    }

    _workAvailable.notify_one();
}


bool DirScanner::wait( const DirScanPtr & scan, int millisec )
{
    std::unique_lock<std::mutex> lock( _mutex );

    if ( scan->_state == DirScan::Done )	// Avoid expensive system clock calls
	return true;

    if ( scan->_state == DirScan::Queued )
    {
	scan->_state = DirScan::Reading;	// The threads will skip it now
	lock.unlock();
	scan->read();
	lock.lock();
	scan->_state	 = DirScan::Done;
	_pendingEntries += scan->entries.size();

	return true;
    }

    return _scanDone.wait_for( lock, std::chrono::milliseconds( millisec ),
			       [&]() { return scan->_state == DirScan::Done; } );
}


void DirScanner::release( const DirScanPtr & scan )
{
    bool wakeUp = false;

    {
	std::lock_guard<std::mutex> lock( _mutex );

	if ( scan->_state == DirScan::Done )
	{
	    bool wasFull     = _pendingEntries > MAX_PENDING_ENTRIES;
	    _pendingEntries -= scan->entries.size();
	    wakeUp	     = wasFull && _pendingEntries <= MAX_PENDING_ENTRIES;
	}

	// If a thread is still reading it, it will find this state when done.

	scan->_state = DirScan::Cancelled;
    }

    if ( wakeUp )
	_workAvailable.notify_all();
}


void DirScanner::threadMain()
{
    std::unique_lock<std::mutex> lock( _mutex );

    while ( true )
    {
	_workAvailable.wait( lock, [this]() { return _stop || canStartReading(); } );

	if ( _stop )
	    return;

	DirScanPtr scan = std::move( _queue.front() );
	_queue.pop_front();

	if ( scan->_state != DirScan::Queued )	// cancelled or read by wait()
	    continue;

	scan->_state = DirScan::Reading;
	++_activeThreads;
	lock.unlock();
	scan->read();
	lock.lock();
	--_activeThreads;

	if ( scan->_state == DirScan::Reading )
	{
	    scan->_state     = DirScan::Done;
	    _pendingEntries += scan->entries.size();
	    _scanDone.notify_all();
	}
	else	// Cancelled in the meantime
	{
	    lock.unlock();
	    scan.reset();	// This might be expensive
	    lock.lock();
	}
    }
}
