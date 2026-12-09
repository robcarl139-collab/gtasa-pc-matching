#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "RenderQueue.h"
#include "RQBuffer.h"
#include "RQBackend.h"
#include "../../../OSWrapper/OS_BASE/OS/OSSemaphore.h"
#include "../../../OSWrapper/OS_BASE/OS/OSThread.h"

// defined in src/texdb/batexdb_runtime.cpp
bool IsLowSpecDevice();
// defined in OS_AND/ANDMain.cpp
extern "C" int IsAndroidPaused;

// PC: the commands are the selected backend's (RQBackend.h, #4685), but for rqFree and rqCopy, this file's
void RQ_Command_rqFree(char *&qData);
void RQ_Command_rqCopy(char *&qData);

bool commandLog;
OSThreadHandle GraphicsThreadHandle;
OSSemaphore GraphicsFlushSemaphore;
OSSemaphore GraphicsFinishSemaphore;
bool KillGraphicsThread;
RenderQueue *renderQueue;
// PC: the backend's caps and bone count, set by its rqInit (rq/es2/RQES2Misc.cpp's or rq/vulkan/RQVKDevice.cpp's), here
// so the backends share them (were RQES2Misc.cpp's)
bool RQCaps[RQC_MAXCAP];
int RQMaxBones;

// PC: $GTASA_PORT_RATE's counters (#4654): what the main thread waited on the queue's thread (flushes, finishes), and
// what the queue's thread spent drawing, swapping (rwmbr_os.cpp's OS_ScreenSwapBuffers) and idle, printed once a real
// second by the queue's thread
static bool rateTrace;
static unsigned int rateFlushes, rateFinishes, rateSleeps;
static unsigned long long rateMainWait, rateIdle;
unsigned long long rqRateSwap;
// PC: platform/platform.h's, for the rate trace's long frames: totals the main thread waited
extern unsigned long long portRateQueueWait;
extern unsigned portRateQueueFlushes, portRateQueueFinishes;

#if defined(_WIN32)
extern "C" __declspec(dllimport) int __stdcall QueryPerformanceCounter(long long *count);
extern "C" __declspec(dllimport) int __stdcall QueryPerformanceFrequency(long long *frequency);
#endif

unsigned long long RQ_Nanoseconds()
{
#if defined(_WIN32)
    // the clang-built Windows exe's (#4688)
    static long long frequency;
    long long count;
    if (!frequency)
        QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&count);
    return (unsigned long long)(count / frequency) * 1000000000ull +
           (unsigned long long)(count % frequency) * 1000000000ull / frequency;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000000000ull + now.tv_nsec;
#endif
}

static void TraceRate()
{
    static unsigned long long start;
    unsigned long long now = RQ_Nanoseconds();
    if (!start)
        start = now;
    if (now - start < 1000000000ull)
        return;
    double real = (now - start) / 1e9, ms = 1e6 * real;
    unsigned long long busy = (now - start) - rateIdle - rqRateSwap;
    fprintf(stderr,
            "rq: %.0f flushes %.0f finishes a second; main thread waited %.0f ms; queue's thread drew %.0f ms, "
            "swapped %.0f ms, idle %.0f ms (%.0f sleeps)\n",
            rateFlushes / real, rateFinishes / real, rateMainWait / ms, busy / ms, rqRateSwap / ms, rateIdle / ms,
            rateSleeps / real);
    start = now;
    rateFlushes = rateFinishes = rateSleeps = 0;
    rateMainWait = rateIdle = rqRateSwap = 0;
}

RenderQueue::RenderQueue()
#if defined(__ANDROID__)
    // Start with a worker; the Android background event returns EGL to SDL's event thread.
    : multiThread(true),
      useMutex(true) // Synchronize with worker until first Android background event.
#else
    : multiThread(true),
      useMutex(true)
#endif
{
    commandMutex = OS_MutexCreate("RenderCommand");
    // 512 KB of commands on low-spec devices, else 1 MB
    queueStart = (char *)malloc(IsLowSpecDevice() ? 0x80000 : 0x100000);
    queueEnd = queueStart + (IsLowSpecDevice() ? 0x80000 : 0x100000);
    renderPointer = queueStart;
    mainPointer = queueStart;
    mainWorkPointer = queueStart;
    flushQueue = false;
    finishQueue = false;
    RQSelectedBackend();  // PC: the first linked, if none was selected
#define RQCOMMAND(name, size) \
    commands[name] = rqBackend.commands[name]; \
    commandSizes[name] = size; \
    commandNames[name] = #name;
#include "RQCommands.inl"
#undef RQCOMMAND
}

RenderQueue::~RenderQueue()
{
    free(queueStart);
    queueStart = queueEnd = NULL;
}

char *RenderQueue::ProcessCommand(char *curPointer)
{
    unsigned int command = *(unsigned int *)curPointer;
    curPointer += sizeof(unsigned int);
    unsigned short flags = command >> 16;
    RQCommand cmd = (RQCommand)(command & 0xffff);
    commands[cmd](curPointer);
    return curPointer;
}

void RenderQueue::Reset()
{
    if (useMutex)
        OS_MutexObtain(commandMutex);
    __sync_fetch_and_sub((u_native *)&mainPointer, mainPointer - queueStart);
    __sync_fetch_and_sub((u_native *)&mainWorkPointer, mainWorkPointer - queueStart);
    __sync_fetch_and_sub((u_native *)&renderPointer, renderPointer - queueStart);
    if (useMutex)
        OS_MutexRelease(commandMutex);
}

bool RenderQueue::Process()
{
    bool ret = false;
    while (true)
    {
        if (useMutex)
            OS_MutexObtain(commandMutex);
        if (renderPointer >= mainPointer)
        {
            if (useMutex)
                OS_MutexRelease(commandMutex);
            break;
        }
        if (useMutex)
            OS_MutexRelease(commandMutex);
        renderPointer = ProcessCommand(renderPointer);
        ret = true;
    }
    return ret;
}

void RenderQueue::Flush()
{
    if (multiThread)
    {
        unsigned long long start = rateTrace ? RQ_Nanoseconds() : 0;
        // PC: seen by the queue's thread before it sleeps, or it's woken (#4654)
        __atomic_store_n(&flushQueue, true, __ATOMIC_SEQ_CST);
        PortRenderQueueWake();
        OS_SemaphoreWait(GraphicsFlushSemaphore);
        if (rateTrace)
        {
            unsigned long long waited = RQ_Nanoseconds() - start;
            rateFlushes++;
            rateMainWait += waited;
            portRateQueueFlushes++;
            portRateQueueWait += waited;
        }
    }
    else
        Reset();
}

void RenderQueue::Finish()
{
    if (multiThread)
    {
        unsigned long long start = rateTrace ? RQ_Nanoseconds() : 0;
        // PC: seen by the queue's thread before it sleeps, or it's woken (#4654)
        __atomic_store_n(&finishQueue, true, __ATOMIC_SEQ_CST);
        PortRenderQueueWake();
        OS_SemaphoreWait(GraphicsFinishSemaphore);
        if (rateTrace)
        {
            unsigned long long waited = RQ_Nanoseconds() - start;
            rateFinishes++;
            rateMainWait += waited;
            portRateQueueFinishes++;
            portRateQueueWait += waited;
        }
    }
}

// PC: what wakes the queue's thread (rwmbr_os.cpp's PortRenderQueueSleep, #4654): commands, a flush, a finish or the
// kill, each stored before the main thread's PortRenderQueueWake
static bool GraphicsThreadHasWork()
{
    return __atomic_load_n(&KillGraphicsThread, __ATOMIC_SEQ_CST) ||
           __atomic_load_n(&renderQueue->flushQueue, __ATOMIC_SEQ_CST) ||
           __atomic_load_n(&renderQueue->finishQueue, __ATOMIC_SEQ_CST) ||
           __atomic_load_n(&renderQueue->renderPointer, __ATOMIC_SEQ_CST) <
               __atomic_load_n(&renderQueue->mainPointer, __ATOMIC_SEQ_CST);
}

unsigned int GraphicsThread(void *data)
{
    OS_ThreadMakeCurrent();
    OS_ThreadSetValue(renderQueue);
    while (!KillGraphicsThread)
    {
        if (IsAndroidPaused)
        {
            OS_ThreadUnmakeCurrent();
            while (IsAndroidPaused)
                OS_ThreadSleep(10000);
            OS_ThreadMakeCurrent();
        }
        bool processed = renderQueue->Process();
        if (renderQueue->flushQueue)
        {
            renderQueue->Process();
            RQIndexBuffer::SetSafe();
            RQVertexBuffer::SetSafe();
            renderQueue->Reset();
            renderQueue->flushQueue = false;
            OS_SemaphorePost(GraphicsFlushSemaphore);
        }
        if (renderQueue->finishQueue)
        {
            renderQueue->Process();
            renderQueue->finishQueue = false;
            OS_SemaphorePost(GraphicsFinishSemaphore);
        }
        if (!processed)
        {
            unsigned long long start = rateTrace ? RQ_Nanoseconds() : 0;
            // PC: sleeps until there is work (Android's: OS_ThreadSleep(30))
            PortRenderQueueSleep(GraphicsThreadHasWork);
            if (rateTrace)
            {
                rateSleeps++;
                rateIdle += RQ_Nanoseconds() - start;
            }
        }
        if (rateTrace)
            TraceRate();
    }
    OS_ThreadUnmakeCurrent();
    return 0;
}

void RenderQueue::Initialize()
{
    renderQueue = new RenderQueue();
    rateTrace = getenv("GTASA_PORT_RATE") != NULL;
    if (renderQueue->multiThread)
    {
        OS_ThreadUnmakeCurrent();
        GraphicsFlushSemaphore = OS_SemaphoreCreate();
        GraphicsFinishSemaphore = OS_SemaphoreCreate();
        GraphicsThreadHandle = OS_ThreadLaunch(GraphicsThread, NULL, 2, "RenderQueue", 0, OSTP_MAX);
    }
}

#if defined(__ANDROID__)
// Called on the SDL event thread only, after SDL has restored the existing EGL context.
bool PortRendererResumeWorker()
{
    if (!renderQueue || renderQueue->multiThread || GraphicsThreadHandle)
        return false;
    renderQueue->Process();
    renderQueue->Reset();
    __atomic_store_n(&KillGraphicsThread, false, __ATOMIC_SEQ_CST);
    OS_ThreadUnmakeCurrent();
    renderQueue->multiThread = true;
    GraphicsThreadHandle = OS_ThreadLaunch(GraphicsThread, NULL, 2, "RenderQueue", 0, OSTP_MAX);
    if (!GraphicsThreadHandle) {
        renderQueue->multiThread = false;
        OS_ThreadMakeCurrent();
        return false;
    }
    return true;
}
#endif

void RenderQueue::Kill()
{
    if (renderQueue->multiThread)
    {
        __atomic_store_n(&KillGraphicsThread, true, __ATOMIC_SEQ_CST);
        PortRenderQueueWake();  // PC: #4654
        OS_ThreadWait(GraphicsThreadHandle);
        OS_ThreadClose(GraphicsThreadHandle);
        GraphicsThreadHandle = NULL;
    }
    delete renderQueue;
}

void RQ_CheckThread()
{
}

void RQ_Command_rqFree(char *&qData)
{
    void *ptr = RQ_PopFromQueue<void *>(qData);
    free(ptr);
}

void RQ_Command_rqCopy(char *&qData)
{
    void *destPtr = RQ_PopFromQueue<void *>(qData);
    void *srcPtr = RQ_PopFromQueue<void *>(qData);
    unsigned int size = RQ_PopFromQueue<unsigned int>(qData);
    memcpy(destPtr, srcPtr, size);
}
