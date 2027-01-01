/*
 *   File name: BtrfindReader.h
 *   Summary:	Getting directory contents from the btrfind daemon
 *   License:	GPL V2 - See file LICENSE for details.
 */


#ifndef BtrfindReader_h
#define BtrfindReader_h

#include <sys/types.h>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <QByteArray>
#include <QCborMap>

#include "DirScanner.h"


namespace QDirStat
{
    class BtrfindReader;
    typedef std::shared_ptr<BtrfindReader> BtrfindReaderPtr;


    /**
     * Client for the btrfind daemon (btrfindd) which keeps an index of all
     * files of the mounted Btrfs subvolumes in memory and updates it with each
     * change on disk. Getting a directory tree from there does not need any
     * disk access, so this is a lot faster than reading it from disk, in
     * particular if nothing is in the kernel's caches yet.
     *
     * The daemon only reports what the user has permissions to see.
     *
     * If anything goes wrong, the caller can always fall back to reading the
     * remaining directories from disk.
     *
     * The environment variable QDIRSTAT_NO_BTRFIND disables this;
     * QDIRSTAT_BTRFIND_SOCKET can be used to connect to another daemon for
     * testing. In that case, an index that is not up to date is accepted.
     **/
    class BtrfindReader
    {
    public:

	enum Status { Ready, Waiting, Failed };

	/**
	 * Connect to the daemon and request the complete tree of directory
	 * 'path'. Return a null pointer if there is no daemon.
	 **/
	static BtrfindReaderPtr open( const QString & path );

	/**
	 * Destructor. This closes the connection.
	 **/
	~BtrfindReader();

	/**
	 * Get the content of the directory with the specified ID: 0 for the
	 * directory passed to open() or DirScanEntry::childId. Each directory
	 * can only be taken once.
	 *
	 * This waits for the data, but not longer than 'millisec'.
	 **/
	Status take( int id, int millisec, DirScanPtr & scan );

	/**
	 * Return 'true' if there was an error, i.e. if everything that is
	 * still missing has to be read from disk.
	 **/
	bool failed();

	/**
	 * Return a message (for the log) about what went wrong.
	 **/
	QString errorMessage();


    private:

	BtrfindReader( int socket, const QByteArray & path, ino_t ino, bool acceptAny );

	void	 threadMain();
	QString	 readTree();	// returns an error message
	bool	 sendRequest( const QCborMap & request );
	bool	 receive( char * buffer, size_t size );
	bool	 receiveReply( QCborMap & reply );
	bool	 parse( const QByteArray & data );
	bool	 deliver( int id, const DirScanPtr & scan );

	const int		_socket;
	const QByteArray	_path;
	const ino_t		_ino;
	const bool		_acceptAny;

	// Used only by the thread

	DirScanPtr		_partialScan;
	int			_partialId;

	// Protected by _mutex

	std::mutex		_mutex;
	std::condition_variable	_changed;
	std::unordered_map<int, DirScanPtr> _scans;
	size_t			_pendingEntries;
	int			_deliveredCount;
	int			_wantedId;
	bool			_finished;
	bool			_failed;
	bool			_stop;
	QString			_error;

	std::thread		_thread;

	BtrfindReader( const BtrfindReader & ) = delete;
	BtrfindReader & operator=( const BtrfindReader & ) = delete;
    };

}	// namespace QDirStat


#endif // ifndef BtrfindReader_h
