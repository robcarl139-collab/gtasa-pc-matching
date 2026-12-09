// The CD stream (IOP/cdstream/CdStream.h) on a pthread reader, in place of eecdstream_osw.cpp's Win32 one.
//
// The same model as PC's: up to MAX_CDIMAGES image files (an image's index in a position's top 8 bits, sectors of 2048
// bytes below), one request per channel queued for one reader thread, CdStreamGetStatus polling a channel and
// CdStreamSync waiting for it. PC reads with overlapped I/O (or seeks and reads on its thread); this reads with
// pread on the thread. One difference on purpose: PC's CdStreamSync tests the request's size and then waits on the
// channel's semaphore, and a read that ends between the two leaves it waiting for good (the loading-screen stalls under
// wine). Here the channel's state is under a mutex and the wait is on a condition, so it can't miss the end.
#include "platform.h"

#include "modloader.h"

#include "IOP/cdstream/CdStream.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__ANDROID__)
#include <sys/mman.h>
#endif
#include <unistd.h>

#define CDSTREAM_SECTOR_SIZE 2048
#define CDSTREAM_IMAGE_SHIFT 24
#define CDSTREAM_SECTOR_MASK 0xffffff

char gCdImageNames[MAX_CDIMAGES][64];

namespace {

struct Channel
{
    unsigned int posn;
    unsigned int size;  // sectors still to read: nonzero while queued or reading
    void *buffer;
    int file;
#if defined(__ANDROID__)
    const char *mapping;
    size_t mappingLength;
#endif
    bool loading;
    int error;
};

int imageFiles[MAX_CDIMAGES];
#if defined(__ANDROID__)
const char *imageMaps[MAX_CDIMAGES];
size_t imageLengths[MAX_CDIMAGES];
#endif
int numChannels;
Channel *channels;
int lastPosnRead;

pthread_t reader;
bool readerRunning;
bool readerStopping;
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t queued = PTHREAD_COND_INITIALIZER;  // a request was added (or the reader should stop)
pthread_cond_t done = PTHREAD_COND_INITIALIZER;    // a request ended
int *queue;  // channels in request order, a ring of numChannels + 1
int queueFirst, queueLast;

void *ReaderMain(void *)
{
    pthread_mutex_lock(&lock);
    for (;;) {
        PortWaitNote("a CD stream request");
        while (queueFirst == queueLast && !readerStopping)
            pthread_cond_wait(&queued, &lock);
        PortWaitNote(NULL);
        if (readerStopping)
            break;
        Channel &channel = channels[queue[queueFirst]];
        channel.loading = true;
        int file = channel.file;
        void *buffer = channel.buffer;
        size_t bytes = (size_t)channel.size * CDSTREAM_SECTOR_SIZE;
        off_t offset = (off_t)channel.posn * CDSTREAM_SECTOR_SIZE;
#if defined(__ANDROID__)
        const char *mapping = channel.mapping;
        size_t mappingLength = channel.mappingLength;
#endif
        pthread_mutex_unlock(&lock);

        int error = 0;
        size_t total = 0;
#if defined(__ANDROID__)
        // Read-only assets: let the kernel page cache serve repeated reads without FUSE pread calls.
        if (mapping && offset >= 0 && (unsigned long long)offset <= mappingLength &&
            bytes <= mappingLength - (size_t)offset) {
            memcpy(buffer, mapping + (size_t)offset, bytes);
            total = bytes;
        }
#endif
        while (total < bytes) {
            ssize_t got = pread(file, (char *)buffer + total, bytes - total, offset + total);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0) {
                // PC's ReadFile succeeds at the end of the file with fewer bytes: only a failure is an error
                if (got < 0)
                    error = CDSTREAM_STATUS_READ_ERROR;
                break;
            }
            total += (size_t)got;
        }

        pthread_mutex_lock(&lock);
        channel.error = error;
        channel.size = 0;
        channel.loading = false;
        queueFirst = (queueFirst + 1) % (numChannels + 1);
        pthread_cond_broadcast(&done);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

}  // namespace

int32 GetGTA3ImgSize()
{
    struct stat info;
    if (imageFiles[0] < 0 || fstat(imageFiles[0], &info) != 0)
        return 0;
    return (int32)info.st_size;
}

void CdStreamInit(int count)
{
    for (int i = 0; i < MAX_CDIMAGES; i++) {
        imageFiles[i] = -1;
        gCdImageNames[i][0] = '\0';
    }
    numChannels = count;
    channels = new Channel[count];
    memset(channels, 0, sizeof(Channel) * count);
    queue = new int[count + 1];
    queueFirst = queueLast = 0;
    readerStopping = false;
    readerRunning = pthread_create(&reader, NULL, ReaderMain, NULL) == 0;
    if (!readerRunning)
        printf("%s: failed to create streaming thread\n", "cdvd_stream");
}

void CdStreamShutdown()
{
    if (readerRunning) {
        pthread_mutex_lock(&lock);
        readerStopping = true;
        pthread_cond_broadcast(&queued);
        pthread_mutex_unlock(&lock);
        pthread_join(reader, NULL);
        readerRunning = false;
    }
    // Reader has stopped; no mapping can still be in use.
    for (int i = 0; i < MAX_CDIMAGES; ++i) {
#if defined(__ANDROID__)
        if (imageMaps[i]) munmap((void *)imageMaps[i], imageLengths[i]);
        imageMaps[i] = NULL;
        imageLengths[i] = 0;
#endif
        if (imageFiles[i] >= 0) close(imageFiles[i]);
        imageFiles[i] = -1;
    }
    delete[] queue;
    delete[] channels;
    queue = NULL;
    channels = NULL;
}

int CdStreamOpen(const char *pFilename, bool)
{
    int i;
    for (i = 0; i < MAX_CDIMAGES; i++)
        if (imageFiles[i] < 0)
            break;
    if (i == MAX_CDIMAGES)
        return 0;
    std::string path = ResolvePath(pFilename);
    // a mod may ship an IMG (or replace gta3.img): PC modloader's std.img does
    // this for the archives gta.dat names
    if (const char *mod = PortModLoaderFile(pFilename))
        path = mod;
    imageFiles[i] = open(path.c_str(), O_RDONLY);
    if (imageFiles[i] < 0)
        return 0;
#if defined(__ANDROID__)
    struct stat info;
    if (fstat(imageFiles[i], &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
        (unsigned long long)info.st_size <= (unsigned long long)(size_t)-1) {
        size_t length = (size_t)info.st_size;
        void *map = mmap(NULL, length, PROT_READ, MAP_PRIVATE, imageFiles[i], 0);
        if (map != MAP_FAILED) {
            imageMaps[i] = (const char *)map;
            imageLengths[i] = length;
            fprintf(stderr, "streaming: mapped %s (%llu bytes)\n", pFilename, (unsigned long long)length);
        }
    }
#endif
    strncpy(gCdImageNames[i], pFilename, sizeof(gCdImageNames[i]) - 1);
    gCdImageNames[i][sizeof(gCdImageNames[i]) - 1] = '\0';
    return i << CDSTREAM_IMAGE_SHIFT;
}

int CdStreamRead(int cid, void *pBuffer, unsigned int posn, unsigned int size)
{
    int image = posn >> CDSTREAM_IMAGE_SHIFT;
    if (cid < 0 || cid >= numChannels || image >= MAX_CDIMAGES || !readerRunning)
        return 0;
    if (!size)
        return 1; // Empty requests must not occupy the reader queue.
    lastPosnRead = posn + size;
    pthread_mutex_lock(&lock);
    Channel &channel = channels[cid];
    if (channel.size || channel.loading) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    channel.file = imageFiles[image];
#if defined(__ANDROID__)
    channel.mapping = imageMaps[image];
    channel.mappingLength = imageLengths[image];
#endif
    channel.error = 0;
    channel.posn = posn & CDSTREAM_SECTOR_MASK;
    channel.size = size;
    channel.buffer = pBuffer;
    if (portRateTrace) {
        portRateCdReads++;
        portRateCdBytes += (unsigned long long)size * CDSTREAM_SECTOR_SIZE;
    }
    queue[queueLast] = cid;
    queueLast = (queueLast + 1) % (numChannels + 1);
    pthread_cond_signal(&queued);
    pthread_mutex_unlock(&lock);
    return 1;
}

int CdStreamGetStatus(int cid)
{
    int status = 0;
    pthread_mutex_lock(&lock);
    Channel &channel = channels[cid];
    if (channel.loading)
        status = CDSTREAM_STATUS_READING;
    else if (channel.size)
        status = CDSTREAM_STATUS_QUEUED;
    else if (channel.error) {
        status = channel.error;
        channel.error = 0;
    }
    pthread_mutex_unlock(&lock);
    return status;
}

int CdStreamGetLastPosn() { return lastPosnRead; }

int CdStreamSync(int cid)
{
    unsigned long long start = portRateTrace ? PortNanoseconds() : 0;
    pthread_mutex_lock(&lock);
    Channel &channel = channels[cid];
    if (channel.size)
        PortWaitNote("the CD stream's read of a channel (CdStreamSync)", &channel);
    while (channel.size)
        pthread_cond_wait(&done, &lock);
    PortWaitNote(NULL);
    channel.loading = false;
    int error = channel.error;
    pthread_mutex_unlock(&lock);
    if (portRateTrace)
        portRateCdWait += PortNanoseconds() - start;
    return error;
}

void CdStreamRemoveImages()
{
    for (int i = 0; i < numChannels; i++)
        CdStreamSync(i);
    for (int i = 0; i < MAX_CDIMAGES; i++) {
#if defined(__ANDROID__)
        if (imageMaps[i]) munmap((void *)imageMaps[i], imageLengths[i]);
        imageMaps[i] = NULL;
        imageLengths[i] = 0;
#endif
        if (imageFiles[i] >= 0)
            close(imageFiles[i]);
        imageFiles[i] = -1;
        gCdImageNames[i][0] = '\0';
    }
}
