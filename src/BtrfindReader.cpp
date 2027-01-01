/*
 *   File name: BtrfindReader.cpp
 *   Summary:	Getting directory contents from the btrfind daemon
 *   License:	GPL V2 - See file LICENSE for details.
 */


#include <errno.h>
#include <stdint.h>
#include <string.h>	// memcpy(), memset()
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>

#include <QCborValue>
#include <QtEndian>

#include "BtrfindReader.h"
#include "Logger.h"

#define DEFAULT_SOCKET		"/run/btrfind/btrfind.sock"

// Read from disk if the daemon does not respond for that long
#define TIMEOUT_SEC		3

#define MAX_FRAME_SIZE		( 64u << 20 )

// Stop reading ahead while there are more than this many directory entries
// that nobody wanted to have yet
#define MAX_PENDING_ENTRIES	200000

using namespace QDirStat;


namespace
{
    // Binary format of the "data" field; see treedump.h in the btrfind sources

    const uint32_t BlockLast	= 1;
    const uint32_t BlockDenied	= 2;
    const uint8_t  EntryDir	= 1;
    const uint8_t  EntryForeign = 2;	// mount point or nested subvolume
    const uint32_t NoChild	= UINT32_MAX;

    struct DumpBlock
    {
	uint32_t id, count, flags, reserved;
    };

    struct DumpEntry
    {
	uint8_t	 flags, reserved;
	uint16_t nameLen;
	uint16_t mode, reserved2;
	uint32_t uid, gid;
	uint32_t nlink;
	uint32_t child;
	int64_t	 mtime;
	uint64_t size;
	uint64_t blocks;
    };

    static_assert( sizeof( DumpBlock ) == 16 && sizeof( DumpEntry ) == 48,
		   "Binary format mismatch" );


    void setEntry( DirScanEntry & entry, const DumpEntry & raw, const char * name )
    {
	entry.name = QString::fromUtf8( name, raw.nameLen );

	// Invalid UTF-8? Then nothing in this program can access that file.
	// Handle it just like DirScan::read().

	if ( entry.name.contains( QChar( QChar::ReplacementCharacter ) ) &&
	     entry.name.toUtf8() != QByteArray::fromRawData( name, raw.nameLen ) )
	{
	    entry.error = ENOENT;
	}

	if ( raw.flags & EntryForeign )
	{
	    entry.needLstat = true;
	    return;
	}

	if ( raw.child != NoChild )
	    entry.childId = (int) raw.child;

	memset( &entry.statInfo, 0, sizeof( entry.statInfo ) );
	entry.statInfo.st_mode	 = raw.mode;
	entry.statInfo.st_nlink	 = raw.nlink;
	entry.statInfo.st_uid	 = raw.uid;
	entry.statInfo.st_gid	 = raw.gid;
	entry.statInfo.st_size	 = raw.size;
	entry.statInfo.st_blocks = raw.blocks;
	entry.statInfo.st_mtime	 = raw.mtime;
	// st_dev is set in LocalDirReadJob: It's the same as the parent's.
    }
}


BtrfindReaderPtr BtrfindReader::open( const QString & path )
{
    if ( qEnvironmentVariableIsSet( "QDIRSTAT_NO_BTRFIND" ) )
	return BtrfindReaderPtr();

    QByteArray socketName = qgetenv( "QDIRSTAT_BTRFIND_SOCKET" );
    bool       acceptAny  = ! socketName.isEmpty();

    if ( socketName.isEmpty() )
	socketName = DEFAULT_SOCKET;

    struct stat	       statInfo;
    struct sockaddr_un addr;
    memset( &addr, 0, sizeof( addr ) );
    addr.sun_family = AF_UNIX;

    if ( socketName.size() >= (int) sizeof( addr.sun_path ) ||
	 lstat( path.toUtf8().constData(), &statInfo ) != 0 )
	return BtrfindReaderPtr();

    memcpy( addr.sun_path, socketName.constData(), socketName.size() );

    int fd = socket( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0 );

    if ( fd < 0 )
	return BtrfindReaderPtr();

    // This also limits the time that connect() may take

    struct timeval timeout = { TIMEOUT_SEC, 0 };
    setsockopt( fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof( timeout ) );
    setsockopt( fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof( timeout ) );

    if ( connect( fd, (struct sockaddr *) &addr, sizeof( addr ) ) != 0 )
    {
	close( fd );	// No daemon; this is perfectly normal
	return BtrfindReaderPtr();
    }

    return BtrfindReaderPtr( new BtrfindReader( fd, path.toUtf8(), statInfo.st_ino, acceptAny ) );
}


BtrfindReader::BtrfindReader( int socket, const QByteArray & path, ino_t ino, bool acceptAny ):
    _socket( socket ),
    _path( path ),
    _ino( ino ),
    _acceptAny( acceptAny ),
    _partialId( -1 ),
    _pendingEntries( 0 ),
    _deliveredCount( 0 ),
    _wantedId( 0 ),
    _finished( false ),
    _failed( false ),
    _stop( false )
{
    _thread = std::thread( [this]() { threadMain(); } );
}


BtrfindReader::~BtrfindReader()
{
    {
	std::lock_guard<std::mutex> lock( _mutex );
	_stop = true;
    }

    _changed.notify_all();
    shutdown( _socket, SHUT_RDWR );	// This wakes up the thread
    _thread.join();
    close( _socket );
}


QString BtrfindReader::errorMessage()
{
    std::lock_guard<std::mutex> lock( _mutex );

    return _error;
}


bool BtrfindReader::failed()
{
    std::lock_guard<std::mutex> lock( _mutex );

    return _failed;
}


BtrfindReader::Status BtrfindReader::take( int id, int millisec, DirScanPtr & scan )
{
    std::unique_lock<std::mutex> lock( _mutex );
    auto it = _scans.find( id );

    if ( it == _scans.end() && ! _finished && ! _failed )
    {
	// Make sure the thread goes on reading, no matter how many other
	// entries are pending: Those might be in excluded directories.

	_wantedId = id;
	_changed.notify_all();
	_changed.wait_for( lock, std::chrono::milliseconds( millisec ), [&]()
	    {
		it = _scans.find( id );
		return it != _scans.end() || _finished || _failed;
	    } );
    }

    if ( it != _scans.end() )
    {
	scan = it->second;
	_scans.erase( it );
	bool wasFull	 = _pendingEntries > MAX_PENDING_ENTRIES;
	_pendingEntries -= scan->entries.size();

	if ( wasFull && _pendingEntries <= MAX_PENDING_ENTRIES )
	    _changed.notify_all();

	return Ready;
    }

    if ( _finished )	// Finished, but this one was missing
    {
	_failed = true;
	_error	= "missing directory in the index";
    }

    return _failed ? Failed : Waiting;
}


void BtrfindReader::threadMain()
{
    QString error = readTree();

    {
	std::lock_guard<std::mutex> lock( _mutex );

	if ( error.isEmpty() )
	    _finished = true;
	else
	{
	    _failed = true;
	    _error  = error;	// Not logging this here: The logger is not thread-safe
	}
    }

    _changed.notify_all();
}


QString BtrfindReader::readTree()
{
    // An old daemon would silently ignore the "tree" request, so let's first
    // ask if it is supported.

    QCborMap reply;

    if ( ! sendRequest( QCborMap { { QString( "op" ), QString( "status" ) } } ) ||
	 ! receiveReply( reply ) )
	return "no response from the daemon";

    if ( ! reply.value( QString( "tree" ) ).toBool() )
	return "the daemon is too old";

    if ( ! sendRequest( QCborMap { { QString( "op"   ), QString( "tree" ) },
				   { QString( "id"   ), 1 },
				   { QString( "path" ), QString::fromUtf8( _path ) } } ) )
	return "sending the request failed";

    bool last = false;

    while ( ! last )
    {
	if ( ! receiveReply( reply ) )
	    return "connection lost";

	if ( reply.value( QString( "op" ) ).toString() != "tree" )
	    continue;	// notifications about changes

	if ( reply.contains( QString( "error" ) ) )
	    return "no index for this directory";

	if ( (ino_t) reply.value( QString( "ino" ) ).toInteger() != _ino )
	    return "the index is for another directory";

	if ( ! reply.value( QString( "live" ) ).toBool() && ! _acceptAny )
	    return "the index is not up to date";

	if ( ! parse( reply.value( QString( "data" ) ).toByteArray() ) )
	    return "invalid data";

	last = reply.value( QString( "last" ) ).toBool();
    }

    return _partialScan ? "incomplete data" : "";
}


bool BtrfindReader::sendRequest( const QCborMap & request )
{
    QByteArray body = QCborValue( request ).toCbor();
    QByteArray frame( 4, 0 );
    qToBigEndian<quint32>( body.size(), frame.data() );
    frame += body;

    return send( _socket, frame.constData(), frame.size(), MSG_NOSIGNAL ) == frame.size();
}


bool BtrfindReader::receive( char * buffer, size_t size )
{
    while ( size > 0 )
    {
	ssize_t count = recv( _socket, buffer, size, 0 );

	if ( count < 0 && errno == EINTR )
	    continue;

	if ( count <= 0 )	// error, timeout or connection closed
	    return false;

	buffer += count;
	size   -= count;
    }

    return true;
}


bool BtrfindReader::receiveReply( QCborMap & reply )
{
    char header[4];

    if ( ! receive( header, sizeof( header ) ) )
	return false;

    quint32 size = qFromBigEndian<quint32>( header );

    if ( size > MAX_FRAME_SIZE )
	return false;

    QByteArray body( size, Qt::Uninitialized );

    if ( ! receive( body.data(), size ) )
	return false;

    QCborValue value = QCborValue::fromCbor( body );
    reply = value.toMap();

    return value.isMap();
}


bool BtrfindReader::parse( const QByteArray & data )
{
    const char * pos = data.constData();
    const char * end = pos + data.size();

    while ( pos < end )
    {
	DumpBlock block;

	if ( (size_t) ( end - pos ) < sizeof( block ) )
	    return false;

	memcpy( &block, pos, sizeof( block ) );
	pos += sizeof( block );

	if ( block.count > (size_t) ( end - pos ) / sizeof( DumpEntry ) )
	    return false;

	if ( ! _partialScan )	// The start of a directory, not a continuation
	{
	    _partialScan = std::make_shared<DirScan>( QString() );
	    _partialId	 = (int) block.id;
	}
	else if ( _partialId != (int) block.id )
	{
	    return false;
	}

	std::vector<DirScanEntry> & entries = _partialScan->entries;
	size_t start = entries.size();
	entries.resize( start + block.count );

	for ( size_t i = start; i < entries.size(); ++i )
	{
	    DumpEntry raw;

	    if ( (size_t) ( end - pos ) < sizeof( raw ) )
		return false;

	    memcpy( &raw, pos, sizeof( raw ) );
	    pos += sizeof( raw );

	    if ( (size_t) ( end - pos ) < raw.nameLen )
		return false;

	    setEntry( entries[i], raw, pos );
	    pos += raw.nameLen;
	}

	if ( block.flags & BlockDenied )
	    _partialScan->result = DirScan::ScanPermissionDenied;

	if ( block.flags & BlockLast )
	{
	    DirScanPtr scan;
	    scan.swap( _partialScan );

	    if ( ! deliver( _partialId, scan ) )
		return false;
	}
    }

    return true;
}


bool BtrfindReader::deliver( int id, const DirScanPtr & scan )
{
    std::unique_lock<std::mutex> lock( _mutex );

    // The directories arrive in the order of their IDs

    if ( id != _deliveredCount )
	return false;

    _changed.wait( lock, [&]()
	{
	    return _stop || _pendingEntries <= MAX_PENDING_ENTRIES || _wantedId >= id;
	} );

    if ( _stop )
	return false;

    ++_deliveredCount;
    _pendingEntries += scan->entries.size();
    _scans[ id ] = scan;

    if ( _wantedId == id )
    {
	lock.unlock();
	_changed.notify_all();
    }

    return true;
}
