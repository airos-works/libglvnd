/*
 * Copyright 2006-2023, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *        Jérôme Duval, korli@users.berlios.de
 *        Philippe Houdoin, philippe.houdoin@free.fr
 *        Stefano Ceccherini, burton666@libero.it
 *        X512, danger_mail@list.ru
 *        Alexander von Gluck IV, kallisti5@unixzen.com
 */

#include <kernel/image.h>

#define EGL_EGL_PROTOTYPES 0
#include <GLView.h>
#include <EGL/egl.h>

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <limits.h>
#include <unistd.h>
#include <math.h>
#include <algorithm>

#include <Autolock.h>
#include <DirectWindow.h>
#include <Referenceable.h>
#include <Screen.h>
#include <Window.h>

#include <pthread.h>
#include <time.h>
#include <vector>

#include <private/interface/DirectWindowPrivate.h>
#include <private/shared/AutoDeleter.h>
#include <private/shared/AutoLocker.h>
#include <private/shared/PthreadMutexLocker.h>

#include "BitmapHook.h"
#include "haiku_glview_present.h"


struct glview_direct_info {
    direct_buffer_info* direct_info;
    bool direct_connected;
    bool enable_direct_mode;

    glview_direct_info();
    ~glview_direct_info();
};

#define LIBEGL_HOOK_LIST(REQUIRED) \
    REQUIRED(PFNEGLGETPROCADDRESSPROC, eglGetProcAddress) \
    REQUIRED(PFNEGLGETDISPLAYPROC, eglGetDisplay) \
    REQUIRED(PFNEGLINITIALIZEPROC, eglInitialize) \
    REQUIRED(PFNEGLCHOOSECONFIGPROC, eglChooseConfig) \
    REQUIRED(PFNEGLBINDAPIPROC, eglBindAPI) \
    REQUIRED(PFNEGLCREATECONTEXTPROC, eglCreateContext) \
    REQUIRED(PFNEGLDESTROYCONTEXTPROC, eglDestroyContext) \
    REQUIRED(PFNEGLMAKECURRENTPROC, eglMakeCurrent) \
    REQUIRED(PFNEGLTERMINATEPROC, eglTerminate) \
    REQUIRED(PFNEGLSWAPBUFFERSPROC, eglSwapBuffers) \
    REQUIRED(PFNEGLSWAPINTERVALPROC, eglSwapInterval) \
    REQUIRED(PFNEGLCREATEWINDOWSURFACEPROC, eglCreateWindowSurface) \
    REQUIRED(PFNEGLCREATEPBUFFERSURFACEPROC, eglCreatePbufferSurface) \
    REQUIRED(PFNEGLDESTROYSURFACEPROC, eglDestroySurface) \
    REQUIRED(PFNEGLGETCURRENTCONTEXTPROC, eglGetCurrentContext) \
    REQUIRED(PFNEGLGETCURRENTDISPLAYPROC, eglGetCurrentDisplay)


class BGLView::Display : public BReferenceable {
public:
#define DISPATCH_TABLE_ENTRY(x, y) x y {};
    LIBEGL_HOOK_LIST(DISPATCH_TABLE_ENTRY)
#undef DISPATCH_TABLE_ENTRY

    EGLDisplay eglDpy {};
    EGLConfig eglCfg {};

private:
    status_t Init();

    pthread_mutex_t fLock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
    status_t fStatus = B_NO_INIT;
    void *libEgl {};

protected:
    virtual    void FirstReferenceAcquired();
    virtual    void LastReferenceReleased();

public:
    Display();
    virtual ~Display() = default;

    status_t InitCheck();
};


// #pragma mark - DirectPresent


/*! A view in a direct window has its frames put straight into the screen by
    the EGL driver (haiku_glview_present.h): this keeps what the window
    system says about the window, answers the driver, and keeps the window
    system from moving the window while a copy is on its way.
*/
class DirectPresent {
public:
    struct GL {
        BLocker* lock;
        PFNEGLMAKECURRENTPROC makeCurrent;
        EGLDisplay display;
        EGLSurface surface;
        EGLContext context;
    };

                                DirectPresent(BGLView* view, void* window,
                                    const GL& gl);
                                ~DirectPresent();

            void                SetGL(const GL& gl);
            void                StopRepresenting();

    // window thread, window locked
            void                Attached();
            void                FrameResized();
    // the window's direct daemon thread
            void                Connected(direct_buffer_info* info);
            void                Enable(bool enabled);

            bool                PresentedDirectly() const
                                    { return fPresentedDirectly; }
            void                Represent(bigtime_t after);

    // haiku_glview_api
    static  const struct haiku_glview_api* Api();

private:
    static  DirectPresent*      _Find(void* window);
    static  bool                _Attach(void* window, void* surface,
                                    void (*represent)(void* surface));
    static  void                _Detach(void* window);
    static  bool                _Target(void* window, int interval,
                                    haiku_glview_target* target);
    static  void                _Presented(void* window, int result);
    static  void                _Completed(void* window);
    static  void                _AcceptFormats(void* window, uint32_t formats);

            bool                _FillTarget(haiku_glview_target* target);
            void                _MarkStale();
            void                _RepresentNow();
    static  status_t            _RepresentWorker(void* data);
            void                _WaitForCopies();

private:
    static  pthread_mutex_t     sListLock;
    static  std::vector<DirectPresent*> sList;

            BGLView*            fView;
            void*               fWindow;        // the view's BitmapHook
            GL                  fGL;

            // what the window system said; held from _Target to _Presented
            pthread_mutex_t     fLock;
            direct_buffer_info* fInfo;
            bool                fConnected;
            bool                fEnabled;
            BRect               fViewFrame;
            BDirectWindow*      fDirectWindow;
            bool                fAskedForDevicePixels;
            bigtime_t           fLastMove;
            bool                fHeld;
            uint32_t            fFormats;       // HAIKU_GLVIEW_FORMAT_*

            // copies the GPU has not finished
            pthread_mutex_t     fCopiesLock;
            pthread_cond_t      fCopiesDone;
            int32               fCopies;

            // the frames that went into the screen
            volatile bool       fPresentedDirectly;
            clipping_rect       fPresentedRects[HAIKU_GLVIEW_MAX_RECTS];
            uint32              fPresentedCount;
            bool                fPresentedChanged;
            bigtime_t           fLastStaleMark;
            int64               fLastPresent;

            // the EGL driver's surface, for putting the last frame back
            void*               fSurface;
            void                (*fRepresent)(void* surface);
            sem_id              fRepresentSem;
            thread_id           fRepresentThread;
            int64               fRepresentAt;
            int32               fRepresentPending;
            int32               fQuit;
};


struct BGLView::Renderer {
    BGLView *view;

    BReference<Display> display;

    EGLContext eglCtx = EGL_NO_CONTEXT;
    EGLSurface eglSurf = EGL_NO_SURFACE;
    uint32_t width = 0;
    uint32_t height = 0;
    // frame buffer pixels per view pixel in width and height (1: view pixels)
    float scale = 1;

    class BitmapHook: public ::BitmapHook {
    private:
        inline Renderer *Base() {return (Renderer*)((char*)this - offsetof(Renderer, fBmpHook));}

    public:
        virtual ~BitmapHook() {};
        void GetSize(uint32_t &width, uint32_t &height) override;
        BBitmap *SetBitmap(BBitmap *bmp) override;
    } fBmpHook;
    pthread_mutex_t fLock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
    ObjectDeleter<BBitmap> fBitmap;
    // One outstanding invalidate is enough: the view always draws whatever
    // bitmap is current when it runs.
    bool fInvalidatePending = false;
    // what eglSwapInterval was last asked for (-1: never)
    int fSwapInterval = -1;
    DirectPresent* fDirect = NULL;

    ~Renderer();
    status_t Init();
    void SwapBuffers();
};


BGLView::Display BGLView::sDisplay;


// How many frame buffer pixels make up a view pixel: 1 unless the desktop is
// scaled (air/OS). BScreen::DeviceScale() is looked up at run time, as
// libbe has it only on air/OS.
static float
device_scale()
{
    typedef float (*DeviceScaleFunction)(BScreen *screen);
    static DeviceScaleFunction deviceScaleFunction
        = (DeviceScaleFunction)dlsym(RTLD_DEFAULT, "_ZN7BScreen11DeviceScaleEv");
    if (deviceScaleFunction == NULL)
        return 1;

    BScreen screen(B_MAIN_SCREEN_ID);
    return deviceScaleFunction(&screen);
}


/*! The pixels of the view's frame: the view's own, or with BGL_DEVICE_PIXELS
    on a scaled desktop the frame buffer pixels it covers, counted as the
    window system places the view (DirectPresent::_FillTarget()) and returned
    with the scale they were counted at. The window is locked, or the view
    is not attached yet.
*/
static void
frame_size(BView *view, bool devicePixels, uint32_t &width, uint32_t &height,
    float &scale)
{
    BRect frame = view->Bounds();
    scale = 1;
#ifdef HAIKU_DIRECT_DEVICE_PIXELS
    if (devicePixels && getenv("HGL_NO_DEVICE_PIXELS") == NULL)
        scale = device_scale();
#endif
    if (!(scale > 1)) {
        scale = 1;
        width = frame.IntegerWidth() + 1;
        height = frame.IntegerHeight() + 1;
        return;
    }

    for (BView *parent = view; parent != NULL; parent = parent->Parent())
        parent->ConvertToParent(&frame);
    width = (uint32_t)(floorf((frame.right + 1) * scale)
        - floorf(frame.left * scale));
    height = (uint32_t)(floorf((frame.bottom + 1) * scale)
        - floorf(frame.top * scale));
}


// #pragma mark - DirectPresent


// A window that has just moved leaves the strip it came off behind for the
// window system to repaint, and a program presenting into the screen many
// times a frame outruns that repaint. While it moves, frames go through the
// window system instead.
static const bigtime_t kSettleAfterMove = 250000;
// A program that presented this recently is drawing: its next frame repairs
// an uncovered window, and the last one is not put back.
static const bigtime_t kDrawingRecently = 100000;
// The window system repaints what it uncovered itself and copies that to the
// screen at the next blank; the last frame goes back once more after it.
static const bigtime_t kRepresentAgainAfter = 50000;
// DirectConnected() has to return within half a second, or app_server gives
// the window up.
static const bigtime_t kCopiesTimeout = 200000;

pthread_mutex_t DirectPresent::sListLock = PTHREAD_MUTEX_INITIALIZER;
std::vector<DirectPresent*> DirectPresent::sList;


DirectPresent::DirectPresent(BGLView* view, void* window, const GL& gl)
    :
    fView(view),
    fWindow(window),
    fGL(gl),
    fInfo((direct_buffer_info*)calloc(1, DIRECT_BUFFER_INFO_AREA_SIZE)),
    fConnected(false),
    fEnabled(false),
    fDirectWindow(NULL),
    fAskedForDevicePixels(false),
    fLastMove(0),
    fHeld(false),
    fFormats(0),
    fCopies(0),
    fPresentedDirectly(false),
    fPresentedCount(0),
    fPresentedChanged(false),
    fLastStaleMark(0),
    fLastPresent(0),
    fSurface(NULL),
    fRepresent(NULL),
    fRepresentSem(-1),
    fRepresentThread(-1),
    fRepresentAt(0),
    fRepresentPending(0),
    fQuit(0)
{
    pthread_mutex_init(&fLock, NULL);
    pthread_mutex_init(&fCopiesLock, NULL);
    pthread_cond_init(&fCopiesDone, NULL);

    PthreadMutexLocker lock(&sListLock);
    sList.push_back(this);
}


DirectPresent::~DirectPresent()
{
    {
        PthreadMutexLocker lock(&sListLock);
        for (size_t i = 0; i < sList.size(); i++) {
            if (sList[i] == this) {
                sList.erase(sList.begin() + i);
                break;
            }
        }
    }
    StopRepresenting();
    _WaitForCopies();

    pthread_cond_destroy(&fCopiesDone);
    pthread_mutex_destroy(&fCopiesLock);
    pthread_mutex_destroy(&fLock);
    free(fInfo);
}


void
DirectPresent::StopRepresenting()
{
    if (fRepresentThread >= 0) {
        atomic_set(&fQuit, 1);
        release_sem(fRepresentSem);
        status_t result;
        wait_for_thread(fRepresentThread, &result);
        fRepresentThread = -1;
    }
    if (fRepresentSem >= 0) {
        delete_sem(fRepresentSem);
        fRepresentSem = -1;
    }
}


void
DirectPresent::SetGL(const GL& gl)
{
    fGL = gl;
}


/*! On a desktop drawn at a higher density a direct window is left
    unconnected - nothing could go into the screen - unless it asks for the
    frame buffer's own pixels; the frame is then enlarged on the way. Asked
    once, when the view is attached: the window system connects the window
    again before SetFlags() returns.
*/
void
DirectPresent::Attached()
{
    FrameResized();

    BDirectWindow* window = dynamic_cast<BDirectWindow*>(fView->Window());
    if (window == NULL || fAskedForDevicePixels)
        return;
    fAskedForDevicePixels = true;
    {
        PthreadMutexLocker lock(&fLock);
        fDirectWindow = window;
    }
#ifdef HAIKU_DIRECT_DEVICE_PIXELS
    if (getenv("HGL_NO_DEVICE_PIXELS") == NULL
        && (window->Flags() & B_DIRECT_DEVICE_PIXELS) == 0) {
        window->SetFlags(window->Flags() | B_DIRECT_DEVICE_PIXELS);
    }
#endif
}


//! Where the view is in its window. The window is locked.
void
DirectPresent::FrameResized()
{
    BRect frame = fView->Bounds();
    for (BView* view = fView; view != NULL; view = view->Parent())
        view->ConvertToParent(&frame);

    PthreadMutexLocker lock(&fLock);
    fViewFrame = frame;
}


/*! What the window system says about the window. It moves the window as soon
    as this returns, so a present on its way has to have landed first.
*/
void
DirectPresent::Connected(direct_buffer_info* info)
{
    if (info == NULL)
        return;

    bool repaint = false;
    {
        PthreadMutexLocker lock(&fLock);
        _WaitForCopies();
        switch (info->buffer_state & B_DIRECT_MODE_MASK) {
            case B_DIRECT_START:
            case B_DIRECT_MODIFY:
                memcpy(fInfo, info, DIRECT_BUFFER_INFO_AREA_SIZE);
                fConnected = true;
                if ((info->buffer_state
                        & (B_BUFFER_MOVED | B_BUFFER_RESIZED)) != 0) {
                    fLastMove = system_time();
                }
                fPresentedChanged = true;
                repaint = fPresentedDirectly;
                break;
            case B_DIRECT_STOP:
                fConnected = false;
                break;
        }
    }

    static const bool trace = getenv("HGL_TRACE") != NULL;
    if (trace) {
        fprintf(stderr, "GLView: DirectConnected: state %#x, %" B_PRIu32
            " clips, window %d,%d-%d,%d, scale %" B_PRIu32 ", bits %p, bpr %"
            B_PRId32 ", drawing area %" B_PRId32 ", view %g,%g-%g,%g, repaint %d\n",
            info->buffer_state, info->clip_list_count,
            (int)info->window_bounds.left, (int)info->window_bounds.top,
            (int)info->window_bounds.right, (int)info->window_bounds.bottom,
#ifdef HAIKU_DIRECT_DEVICE_PIXELS
            info->device_scale, info->bits, info->bytes_per_row,
            info->drawing_bits_area,
#else
            (uint32)0, info->bits, info->bytes_per_row, (int32)-1,
#endif
            fViewFrame.left, fViewFrame.top,
            fViewFrame.right, fViewFrame.bottom, repaint);
    }

    // How a direct window learns that it was uncovered: the window system
    // clears what it exposed and expects the window to paint it again.
    if (repaint) {
        Represent(0);
        Represent(kRepresentAgainAfter);
    }
}


void
DirectPresent::Enable(bool enabled)
{
    PthreadMutexLocker lock(&fLock);
    fEnabled = enabled;
}


/*! Puts the last frame back into the screen, now or a little later, unless
    the program is still drawing.
*/
void
DirectPresent::Represent(bigtime_t after)
{
    if (fRepresent == NULL || !fPresentedDirectly)
        return;
    if (after == 0) {
        _RepresentNow();
        return;
    }

    if (fRepresentSem < 0) {
        fRepresentSem = create_sem(0, "GLView represent");
        if (fRepresentSem < 0)
            return;
        fRepresentThread = spawn_thread(_RepresentWorker, "GLView represent",
            B_DISPLAY_PRIORITY, this);
        if (fRepresentThread < 0)
            return;
        resume_thread(fRepresentThread);
    }
    atomic_set64(&fRepresentAt, system_time() + after);
    if (atomic_get_and_set(&fRepresentPending, 1) == 0)
        release_sem_etc(fRepresentSem, 1, B_DO_NOT_RESCHEDULE);
}


/*static*/ status_t
DirectPresent::_RepresentWorker(void* data)
{
    DirectPresent* self = (DirectPresent*)data;
    while (acquire_sem(self->fRepresentSem) == B_OK) {
        if (atomic_get(&self->fQuit) != 0)
            break;
        bigtime_t at;
        while ((at = atomic_get64(&self->fRepresentAt)) > system_time())
            snooze_until(at, B_SYSTEM_TIMEBASE);
        atomic_set(&self->fRepresentPending, 0);
        if (atomic_get(&self->fQuit) != 0)
            break;
        self->_RepresentNow();
    }
    return B_OK;
}


/*! With the view's GL context, which is only to be had while the program is
    not inside LockGL(); a program that is will draw again anyway.
*/
void
DirectPresent::_RepresentNow()
{
    static const bool trace = getenv("HGL_TRACE") != NULL;
    if (fRepresent == NULL || !fPresentedDirectly
        || system_time() - atomic_get64(&fLastPresent) < kDrawingRecently
        || fGL.lock == NULL || fGL.lock->LockWithTimeout(0) != B_OK) {
        if (trace) {
            fprintf(stderr, "GLView: represent: not now (%d %d %" B_PRIdBIGTIME
                " us since a frame)\n", fRepresent != NULL, fPresentedDirectly,
                system_time() - atomic_get64(&fLastPresent));
        }
        return;
    }
    const bool makeCurrent = fGL.lock->CountLocks() == 1;
    if (makeCurrent
        && fGL.makeCurrent(fGL.display, fGL.surface, fGL.surface,
            fGL.context) != EGL_TRUE) {
        if (trace)
            fprintf(stderr, "GLView: represent: eglMakeCurrent failed\n");
        fGL.lock->Unlock();
        return;
    }
    if (trace)
        fprintf(stderr, "GLView: represent\n");
    fRepresent(fSurface);
    if (makeCurrent) {
        fGL.makeCurrent(fGL.display, EGL_NO_SURFACE, EGL_NO_SURFACE,
            EGL_NO_CONTEXT);
    }
    fGL.lock->Unlock();
}


//! Waits for the GPU to finish the copies on their way. fLock is held.
void
DirectPresent::_WaitForCopies()
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += (kCopiesTimeout % 1000000) * 1000;
    deadline.tv_sec += kCopiesTimeout / 1000000 + deadline.tv_nsec / 1000000000;
    deadline.tv_nsec %= 1000000000;

    PthreadMutexLocker lock(&fCopiesLock);
    while (fCopies > 0) {
        if (pthread_cond_timedwait(&fCopiesDone, &fCopiesLock, &deadline)
                == ETIMEDOUT)
            break;
    }
}


/*! Where the frame goes, in frame buffer pixels. With B_DIRECT_DEVICE_PIXELS
    the window system speaks in them and says how many make up one of the
    view's (device_scale); without, the window is only connected at 100 %.
    The view is placed as the window system enlarges what is drawn in the
    window (DirectWindowInfo.cpp). fLock is held.
*/
bool
DirectPresent::_FillTarget(haiku_glview_target* target)
{
    if (!fEnabled || !fConnected
        || (fInfo->buffer_state & B_DIRECT_MODE_MASK) == B_DIRECT_STOP
        || fInfo->bits == NULL || fInfo->bytes_per_row == 0
        || (fInfo->pixel_format != B_RGB32 && fInfo->pixel_format != B_RGBA32
            && !(fInfo->pixel_format == B_RGB30
                && (fFormats & HAIKU_GLVIEW_FORMAT_RGB30) != 0))
        || fInfo->clip_list_count == 0
        || system_time() - fLastMove < kSettleAfterMove)
        return false;

#ifdef HAIKU_DIRECT_DEVICE_PIXELS
    const uint32 deviceScale = fInfo->device_scale;
#else
    const uint32 deviceScale = 0;
#endif
    const float scale = deviceScale > 100 ? deviceScale / 100.0f : 1.0f;
    const int32 left = fInfo->window_bounds.left
        + (int32)floorf(fViewFrame.left * scale);
    const int32 top = fInfo->window_bounds.top
        + (int32)floorf(fViewFrame.top * scale);
    const int32 right = fInfo->window_bounds.left
        + (int32)floorf((fViewFrame.right + 1) * scale) - 1;
    const int32 bottom = fInfo->window_bounds.top
        + (int32)floorf((fViewFrame.bottom + 1) * scale) - 1;
    if (right < left || bottom < top)
        return false;

    uint32 count = 0;
    for (uint32 i = 0; i < fInfo->clip_list_count; i++) {
        const clipping_rect& clip = fInfo->clip_list[i];
        const int32 l = std::max(clip.left, left);
        const int32 t = std::max(clip.top, top);
        const int32 r = std::min(clip.right, right);
        const int32 b = std::min(clip.bottom, bottom);
        if (r < l || b < t)
            continue;
        if (count == HAIKU_GLVIEW_MAX_RECTS)
            return false;
        target->rects[count * 4 + 0] = l;
        target->rects[count * 4 + 1] = t;
        target->rects[count * 4 + 2] = r;
        target->rects[count * 4 + 3] = b;
        count++;
    }
    if (count == 0)
        return false;

    target->origin_x = left;
    target->origin_y = top;
    target->dest_width = right - left + 1;
    target->dest_height = bottom - top + 1;
    target->filter = (deviceScale % 100) != 0;
    target->front_bytes_per_row = fInfo->bytes_per_row;
    target->rect_count = count;

    fPresentedChanged = fPresentedChanged || count != fPresentedCount
        || memcmp(fPresentedRects, target->rects, sizeof(int32) * 4 * count) != 0;
    memcpy(fPresentedRects, target->rects, sizeof(int32) * 4 * count);
    fPresentedCount = count;
    return true;
}


/*! The window system draws into a copy of the screen of its own and copies
    that to the frame buffer; the frame went into the frame buffer only. Told
    so, it takes those pixels from the frame buffer when it moves the window
    or reads the screen instead of using its copy. Once a display frame, or
    at once when what can be seen of the window changed; never waiting for
    the window, whose thread may be waiting for this one.
*/
void
DirectPresent::_MarkStale()
{
#ifdef HAIKU_DIRECT_DEVICE_PIXELS
    const bigtime_t now = system_time();
    clipping_rect rects[HAIKU_GLVIEW_MAX_RECTS];
    uint32 count;
    BDirectWindow* window;
    {
        PthreadMutexLocker lock(&fLock);
        if (fDirectWindow == NULL || fInfo->drawing_bits_area < 0
            || (!fPresentedChanged && now - fLastStaleMark < 16000))
            return;
        window = fDirectWindow;
        count = fPresentedCount;
        memcpy(rects, fPresentedRects, sizeof(clipping_rect) * count);
    }
    if (window->LockWithTimeout(0) != B_OK)
        return;
    window->MarkDrawingBitsStale(rects, count);
    window->Unlock();

    PthreadMutexLocker lock(&fLock);
    fPresentedChanged = false;
    fLastStaleMark = now;
#endif
}


/*static*/ DirectPresent*
DirectPresent::_Find(void* window)
{
    PthreadMutexLocker lock(&sListLock);
    for (size_t i = 0; i < sList.size(); i++) {
        if (sList[i]->fWindow == window)
            return sList[i];
    }
    return NULL;
}


/*static*/ bool
DirectPresent::_Attach(void* window, void* surface,
    void (*represent)(void* surface))
{
    DirectPresent* self = _Find(window);
    if (self == NULL)
        return false;
    self->fSurface = surface;
    self->fRepresent = represent;
    return true;
}


/*static*/ void
DirectPresent::_Detach(void* window)
{
    DirectPresent* self = _Find(window);
    if (self == NULL)
        return;
    self->StopRepresenting();
    self->fRepresent = NULL;
    self->fSurface = NULL;
}


/*static*/ bool
DirectPresent::_Target(void* window, int interval, haiku_glview_target* target)
{
    DirectPresent* self = _Find(window);
    if (self == NULL)
        return false;

    pthread_mutex_lock(&self->fLock);
    bool ok = self->_FillTarget(target);
    if (ok && interval > 0) {
        // Wait for the display to finish the frame it is showing, so that
        // the copy, a millisecond or so, lands ahead of the beam.
        pthread_mutex_unlock(&self->fLock);
        BScreen(B_MAIN_SCREEN_ID).WaitForRetrace(50000);
        pthread_mutex_lock(&self->fLock);
        ok = self->_FillTarget(target);
    }
    if (!ok) {
        static const bool trace = getenv("HGL_TRACE") != NULL;
        if (trace && self->fPresentedDirectly) {
            fprintf(stderr, "GLView: not into the screen: enabled %d, "
                "connected %d, %" B_PRIu32 " clips, since move %" B_PRIdBIGTIME
                " us\n", self->fEnabled, self->fConnected,
                self->fInfo->clip_list_count, system_time() - self->fLastMove);
        }
        self->fPresentedDirectly = false;
        pthread_mutex_unlock(&self->fLock);
        return false;
    }
    self->fHeld = true;
    return true;
}


/*static*/ void
DirectPresent::_Presented(void* window, int result)
{
    DirectPresent* self = _Find(window);
    if (self == NULL || !self->fHeld)
        return;

    self->fPresentedDirectly = result != HAIKU_GLVIEW_NOT_PRESENTED;
    if (result == HAIKU_GLVIEW_PRESENTED_ASYNC) {
        PthreadMutexLocker lock(&self->fCopiesLock);
        self->fCopies++;
    }
    // the program's own frames, not the last one put back
    if (result == HAIKU_GLVIEW_PRESENTED_ASYNC)
        atomic_set64(&self->fLastPresent, system_time());
    self->fHeld = false;
    pthread_mutex_unlock(&self->fLock);

    if (result != HAIKU_GLVIEW_NOT_PRESENTED)
        self->_MarkStale();
}


/*static*/ void
DirectPresent::_Completed(void* window)
{
    DirectPresent* self = _Find(window);
    if (self == NULL)
        return;
    PthreadMutexLocker lock(&self->fCopiesLock);
    if (self->fCopies > 0)
        self->fCopies--;
    pthread_cond_broadcast(&self->fCopiesDone);
}


/*static*/ void
DirectPresent::_AcceptFormats(void* window, uint32_t formats)
{
    DirectPresent* self = _Find(window);
    if (self == NULL)
        return;
    PthreadMutexLocker lock(&self->fLock);
    self->fFormats = formats;
}


/*static*/ const struct haiku_glview_api*
DirectPresent::Api()
{
    static const struct haiku_glview_api api = {
        HAIKU_GLVIEW_API_VERSION,
        _Attach,
        _Detach,
        _Target,
        _Presented,
        _Completed,
        _AcceptFormats,
    };
    return &api;
}


extern "C" __attribute__((visibility("default"))) const struct haiku_glview_api*
haiku_glview_api(void)
{
    return DirectPresent::Api();
}



BGLView::Display::Display()
{
    fReferenceCount = 0;
}

status_t BGLView::Display::InitCheck()
{
    PthreadMutexLocker lock(&fLock);
    return fStatus;
}

void BGLView::Display::FirstReferenceAcquired()
{
    PthreadMutexLocker lock(&fLock);
    fStatus = Init();
}

void BGLView::Display::LastReferenceReleased()
{
    PthreadMutexLocker lock(&fLock);

    if (fStatus < B_OK)
        return;

    fStatus = B_NO_INIT;

    if (eglDpy == eglGetCurrentDisplay())
        eglMakeCurrent(eglDpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    eglTerminate(eglDpy); eglDpy = NULL;
    dlclose(libEgl); libEgl = NULL;
}

/* Opens the libEGL of this libGL's own GL stack: the one next to it. Haiku's
 * runtime loader hands out any library already loaded under the name asked
 * for, wherever it came from, and a program can have two GL stacks loaded:
 * a program that links Summit's web engine (summit_webkit) has the engine's
 * private libEGL.so.1 before it draws into a BGLView, and opened by its name
 * that one would render the program's views with the engine's Mesa
 * (airos-works/haiku#131). By its path it is a library of its own. */
static void*
OpenOwnEgl()
{
    static const char kName[] = "libEGL.so.1";
    Dl_info info;
    if (dladdr((void*)&OpenOwnEgl, &info) != 0 && info.dli_fname != NULL) {
        const char* slash = strrchr(info.dli_fname, '/');
        if (slash != NULL) {
            char path[PATH_MAX];
            int length = snprintf(path, sizeof(path), "%.*s/%s",
                (int)(slash - info.dli_fname), info.dli_fname, kName);
            if (length > 0 && length < (int)sizeof(path)
                && access(path, R_OK) == 0) {
                void* library = dlopen(path, RTLD_LOCAL);
                if (library != NULL)
                    return library;
            }
        }
    }
    return dlopen(kName, RTLD_LOCAL);
}

status_t BGLView::Display::Init()
{
    libEgl = OpenOwnEgl();
    if (libEgl == NULL) {
        fprintf(stderr, "[!] libEGL.so.1 not found\n");
        return B_ERROR;
    }

#define DISPATCH_TABLE_ENTRY(x, y) \
    *(void**)&y = dlsym(libEgl, #y); \
    if (y == NULL) { \
        fprintf(stderr, "[!] libEGL symbol " #y " not found\n"); \
        return B_ERROR; \
    }
    LIBEGL_HOOK_LIST(DISPATCH_TABLE_ENTRY)
#undef DISPATCH_TABLE_ENTRY

    eglDpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (eglDpy == EGL_NO_DISPLAY) {
        fprintf(stderr, "[!] eglGetDisplay failed to obtain EGL_DEFAULT_DISPLAY\n");
        return B_ERROR;
    }

    EGLint major, minor;
    EGLBoolean result = eglInitialize(eglDpy, &major, &minor);
    if (result != EGL_TRUE) {
        fprintf(stderr, "[!] eglInitialize failed for EGL_DEFAULT_DISPLAY\n");
        return B_ERROR;
    }

    EGLint numConfigs;
    static const EGLint configAttribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_BLUE_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_RED_SIZE, 8,
        EGL_DEPTH_SIZE, 8,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_NONE
    };
    result = eglChooseConfig(eglDpy, configAttribs, &eglCfg, 1, &numConfigs);
    if (result != EGL_TRUE || numConfigs <= 0) {
        fprintf(stderr, "[!] eglChooseDisplay failed\n");
        return B_ERROR;
    }

    return B_OK;
}

void BGLView::Renderer::BitmapHook::GetSize(uint32_t &width, uint32_t &height)
{
    PthreadMutexLocker lock(&Base()->fLock);
    width = Base()->width;
    height = Base()->height;
}

BBitmap *BGLView::Renderer::BitmapHook::SetBitmap(BBitmap *bmp)
{
    BBitmap* oldBmp;
    bool notify;
    {
        PthreadMutexLocker lock(&Base()->fLock);
        oldBmp = Base()->fBitmap.Detach();
        Base()->fBitmap.SetTo(bmp);
        notify = !Base()->fInvalidatePending;
        Base()->fInvalidatePending = true;
    }
    // Post outside fLock. BGLView::Draw takes the same lock on the window
    // thread, so a swapping thread that blocks here on a full window port
    // while holding it stops that thread from draining the port at all.
    // Coalescing also keeps an unthrottled renderer from flooding the port.
    if (notify)
        BMessenger(Base()->view).SendMessage(B_INVALIDATE);
    return oldBmp;
}

status_t BGLView::Renderer::Init()
{
    display = &BGLView::sDisplay;
    if (display->InitCheck() < B_OK)
        return display->InitCheck();

    EGLContext shareCtx = EGL_NO_CONTEXT;
    if ((view->fOptions & BGL_SHARE_CONTEXT) != 0) {
        shareCtx = display->eglGetCurrentContext();
    }

    EGLBoolean result = display->eglBindAPI(EGL_OPENGL_API);
    if (result != EGL_TRUE) {
        fprintf(stderr, "[!] eglBindAPI failed\n");
        return B_ERROR;
    }

    eglCtx = display->eglCreateContext(display->eglDpy, display->eglCfg, shareCtx, NULL);
    if (eglCtx == NULL) {
        fprintf(stderr, "[!] eglCreateContext failed\n");
        return B_ERROR;
    }

    frame_size(view, (view->fOptions & BGL_DEVICE_PIXELS) != 0, width, height,
        scale);

    // before the surface, which the EGL driver attaches to it
    DirectPresent::GL gl = {};
    fDirect = new(std::nothrow) DirectPresent(view, &fBmpHook, gl);

    eglSurf = display->eglCreateWindowSurface(display->eglDpy, display->eglCfg,
            (EGLNativeWindowType)&fBmpHook, NULL);
    if (eglSurf == NULL) {
        fprintf(stderr, "[!] eglCreateWindowSurface failed\n");
        return B_ERROR;
    }

    if (fDirect != NULL) {
        gl.lock = &view->fDisplayLock;
        gl.makeCurrent = display->eglMakeCurrent;
        gl.display = display->eglDpy;
        gl.surface = eglSurf;
        gl.context = eglCtx;
        fDirect->SetGL(gl);
    }

    return B_OK;
}

BGLView::Renderer::~Renderer()
{
    if (fDirect != NULL)
        fDirect->StopRepresenting();
    if (display->InitCheck() < B_OK) {
        delete fDirect;
        return;
    }

    if (display->eglDpy == display->eglGetCurrentDisplay()
            && eglCtx == display->eglGetCurrentContext())
        display->eglMakeCurrent(display->eglDpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    if (eglSurf != EGL_NO_SURFACE) {
        display->eglDestroySurface(display->eglDpy, eglSurf);
        eglSurf = EGL_NO_SURFACE;
    }

    if (eglCtx != EGL_NO_CONTEXT) {
        display->eglDestroyContext(display->eglDpy, eglCtx);
        eglCtx = EGL_NO_CONTEXT;
    }

    // the EGL driver has waited for its copies and detached
    delete fDirect;
    fDirect = NULL;
}

void BGLView::Renderer::SwapBuffers()
{
    display->eglSwapBuffers(display->eglDpy, eglSurf);
}

// #pragma mark -

BGLView::BGLView(BRect rect, const char* name, ulong resizingMode, ulong mode,
    ulong options)
    :
    BView(rect, name, B_FOLLOW_ALL_SIDES, mode | B_WILL_DRAW | B_FRAME_EVENTS),
    fGc(NULL),
    fOptions(options),
    fDrawLock("BGLView draw lock"),
    fDisplayLock("BGLView display lock"),
    fClipInfo(NULL),
    fRenderer(new Renderer{.view = this})
{
    if (fRenderer->Init() < B_OK) {
        delete fRenderer;
        fRenderer = NULL;
    }
}

// BeOS compatibility: contrary to others BView's contructors,
// BGLView one wants a non-const name argument.
BGLView::BGLView(BRect rect, char* name, ulong resizingMode, ulong mode,
    ulong options)
    :
    BView(rect, name, B_FOLLOW_ALL_SIDES, mode | B_WILL_DRAW | B_FRAME_EVENTS),
    fGc(NULL),
    fOptions(options),
    fDrawLock("BGLView draw lock"),
    fDisplayLock("BGLView display lock"),
    fClipInfo(NULL),
    fRenderer(new Renderer{.view = this})
{
    if (fRenderer->Init() < B_OK) {
        delete fRenderer;
        fRenderer = NULL;
    }
}

BGLView::~BGLView()
{
    delete fRenderer;
    delete fClipInfo;
}

void
BGLView::LockGL()
{
    fDisplayLock.Lock();

    if (fRenderer != NULL && fDisplayLock.CountLocks() == 1) {
        fRenderer->display->eglMakeCurrent(fRenderer->display->eglDpy, fRenderer->eglSurf,
            fRenderer->eglSurf, fRenderer->eglCtx);
    }
}

void
BGLView::UnlockGL()
{
    thread_id lockerThread = fDisplayLock.LockingThread();
    thread_id callerThread = find_thread(NULL);

    if (lockerThread != B_ERROR && lockerThread != callerThread) {
        printf("UnlockGL is called from wrong thread, lockerThread: %d, callerThread: %d\n",
            (int)lockerThread, (int)callerThread);
    }

    if (fRenderer != NULL && fDisplayLock.CountLocks() == 1) {
        fRenderer->display->eglMakeCurrent(fRenderer->display->eglDpy, EGL_NO_SURFACE,
            EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    fDisplayLock.Unlock();
}

void
BGLView::SwapBuffers()
{
    SwapBuffers(false);
}

void
BGLView::SwapBuffers(bool vSync)
{
    _LockDraw();
    if (fRenderer != NULL) {
        // SwapBuffers(true) waits for the display's blank: before a frame is
        // copied into the screen, so that it lands whole, or after it went
        // to the window system, which paces the program to the display.
        // SwapBuffers() does not wait, unless HGL_VSYNC is set. EGL's own
        // default is to wait, so it is always told.
        static const bool sForceVSync = getenv("HGL_VSYNC") != NULL;
        const int interval = vSync || sForceVSync ? 1 : 0;
        if (fRenderer->fSwapInterval != interval
            && fRenderer->display->eglSwapInterval(fRenderer->display->eglDpy,
                interval) == EGL_TRUE) {
            fRenderer->fSwapInterval = interval;
        }
        fRenderer->SwapBuffers();
    }
    _UnlockDraw();
}


BView*
BGLView::EmbeddedView()
{
    return NULL;
}

void*
BGLView::GetGLProcAddress(const char* procName)
{
    if (fRenderer != NULL)
        return (void*)fRenderer->display->eglGetProcAddress(procName);
    return NULL;
}

status_t
BGLView::CopyPixelsOut(BPoint source, BBitmap* dest)
{
    if (!dest || !dest->Bounds().IsValid())
        return B_BAD_VALUE;

    return ENOSYS;
}

status_t
BGLView::CopyPixelsIn(BBitmap* source, BPoint dest)
{
    if (!source || !source->Bounds().IsValid())
        return B_BAD_VALUE;

    return ENOSYS;
}

/*! Mesa's GLenum is not ulong but uint, so we can't use GLenum
    without breaking this method signature.
    Instead, we have to use the effective BeOS's SGI OpenGL GLenum type:
    unsigned long.
 */
void
BGLView::ErrorCallback(unsigned long errorCode)
{
    char msg[32];
    sprintf(msg, "GL: Error code $%04lx.", errorCode);
    // TODO: under BeOS R5, it call debugger(msg);
    fprintf(stderr, "%s\n", msg);
}

void
BGLView::Draw(BRect updateRect)
{
    // The last frame went into the screen itself; the bitmap is older than
    // it. It is put back from the GPU instead (or the program's next frame
    // does it).
    if (fRenderer != NULL && fRenderer->fDirect != NULL
        && fRenderer->fDirect->PresentedDirectly()) {
        fRenderer->fDirect->Represent(kRepresentAgainAfter);
        return;
    }

    BRegion region(updateRect);
    if (fRenderer != NULL) {
        PthreadMutexLocker lock(&fRenderer->fLock);
        // Cleared before drawing, so a swap that lands during the draw asks
        // for another one instead of being dropped.
        fRenderer->fInvalidatePending = false;
        if (fRenderer->fBitmap.IsSet()) {
            // The frame is rendered in view pixels and app_server enlarges
            // it to the frame buffer. At a fractional scale the nearest
            // pixel doubles every other row and column (a one pixel line
            // turns one or two pixels wide); filtering keeps the image even,
            // as macOS and Wayland compositors do. Whole scales stay exact.
            BRect bounds = fRenderer->fBitmap->Bounds();
#ifdef HAIKU_DIRECT_DEVICE_PIXELS
            if (fRenderer->scale > 1) {
                // BGL_DEVICE_PIXELS: the frame has the frame buffer's pixels
                // already, and goes there one to one
                DrawBitmap(fRenderer->fBitmap.Get(), bounds, Bounds(),
                    B_DEVICE_PIXEL_BITMAP);
                region.Exclude(BRect(0, 0,
                    ceilf((bounds.Width() + 1) / fRenderer->scale) - 1,
                    ceilf((bounds.Height() + 1) / fRenderer->scale) - 1));
            } else
#endif
            {
                float scale = device_scale();
                uint32 options = scale != floorf(scale)
                    ? B_FILTER_BITMAP_BILINEAR : 0;
                DrawBitmap(fRenderer->fBitmap.Get(), bounds, bounds, options);
                region.Exclude(bounds);
            }
        }
    }
    FillRegion(&region, B_SOLID_LOW);

	if (fRenderer == NULL) {
		MovePenTo(8, 32);
		DrawString("No EGL renderer available!");
	}
}

void
BGLView::AttachedToWindow()
{
    BView::AttachedToWindow();

    uint32_t width = Bounds().IntegerWidth() + 1;
    uint32_t height = Bounds().IntegerHeight() + 1;
    if (fRenderer != NULL) {
        float scale;
        frame_size(this, (fOptions & BGL_DEVICE_PIXELS) != 0, width, height,
            scale);
        PthreadMutexLocker lock(&fRenderer->fLock);
        fRenderer->width = width;
        fRenderer->height = height;
        fRenderer->scale = scale;
    }
    if (fRenderer != NULL && fRenderer->fDirect != NULL)
        fRenderer->fDirect->Attached();

    // Set default OpenGL viewport:
    LockGL();
    glViewport(0, 0, width, height);
    UnlockGL();
}

void BGLView::GetPreferredSize(float* _width, float* _height)
{
    if (_width)
        *_width = 0;
    if (_height)
        *_height = 0;
}

/*! From the window's BDirectWindow::DirectConnected(): where the window is
    on the screen and what of it can be seen. With EnableDirectMode(true)
    frames then go straight into the screen, copied there by the GPU.
*/
void
BGLView::DirectConnected(direct_buffer_info* info)
{
    if (fRenderer != NULL && fRenderer->fDirect != NULL)
        fRenderer->fDirect->Connected(info);
}


void
BGLView::EnableDirectMode(bool enabled)
{
    if (fRenderer != NULL && fRenderer->fDirect != NULL)
        fRenderer->fDirect->Enable(enabled);
}

void BGLView::FrameResized(float width, float height)
{
    BView::FrameResized(width, height);

    if (fRenderer != NULL) {
        uint32_t frameWidth, frameHeight;
        float scale;
        frame_size(this, (fOptions & BGL_DEVICE_PIXELS) != 0, frameWidth,
            frameHeight, scale);
        PthreadMutexLocker lock(&fRenderer->fLock);
        fRenderer->width = frameWidth;
        fRenderer->height = frameHeight;
        fRenderer->scale = scale;
    }
    if (fRenderer != NULL && fRenderer->fDirect != NULL)
        fRenderer->fDirect->FrameResized();
}


void
BGLView::DrawableSize(uint32* width, uint32* height)
{
    uint32 frameWidth = Bounds().IntegerWidth() + 1;
    uint32 frameHeight = Bounds().IntegerHeight() + 1;
    if (fRenderer != NULL) {
        PthreadMutexLocker lock(&fRenderer->fLock);
        frameWidth = fRenderer->width;
        frameHeight = fRenderer->height;
    }
    if (width != NULL)
        *width = frameWidth;
    if (height != NULL)
        *height = frameHeight;
}


// forward to base class
void BGLView::AllAttached() {
    BView::AllAttached();
}

void BGLView::DetachedFromWindow() {
    BView::DetachedFromWindow();
}

void BGLView::AllDetached() {
    BView::AllDetached();
}

status_t BGLView::Perform(perform_code d, void* arg) {
    return BView::Perform(d, arg);
}

status_t BGLView::Archive(BMessage* data, bool deep) const {
    return BView::Archive(data, deep);
}

void BGLView::MessageReceived(BMessage* msg) {
    BView::MessageReceived(msg);
}

void BGLView::SetResizingMode(uint32 mode) {
    BView::SetResizingMode(mode);
}

void BGLView::Show() {
    BView::Show();
}

void BGLView::Hide() {
    BView::Hide();
}

BHandler* BGLView::ResolveSpecifier(BMessage* msg, int32 index, BMessage* specifier,
        int32 form, const char* property) {
    return BView::ResolveSpecifier(msg, index, specifier, form, property);
}

status_t BGLView::GetSupportedSuites(BMessage* data) {
    return BView::GetSupportedSuites(data);
}

void BGLView::_LockDraw()
{
    if (!fClipInfo || !fClipInfo->enable_direct_mode)
        return;

    fDrawLock.Lock();
}

void BGLView::_UnlockDraw()
{
    if (!fClipInfo || !fClipInfo->enable_direct_mode)
        return;

    fDrawLock.Unlock();
}

//---- virtual reserved methods ----------

void BGLView::_ReservedGLView1() {}
void BGLView::_ReservedGLView2() {}
void BGLView::_ReservedGLView3() {}
void BGLView::_ReservedGLView4() {}
void BGLView::_ReservedGLView5() {}
void BGLView::_ReservedGLView6() {}
void BGLView::_ReservedGLView7() {}
void BGLView::_ReservedGLView8() {}

// #pragma mark -

const char* color_space_name(color_space space)
{
#define C2N(a)    case a:    return #a

    switch (space) {
    C2N(B_RGB24);
    C2N(B_RGB32);
    C2N(B_RGBA32);
    C2N(B_RGB32_BIG);
    C2N(B_RGBA32_BIG);
    C2N(B_GRAY8);
    C2N(B_GRAY1);
    C2N(B_RGB16);
    C2N(B_RGB15);
    C2N(B_RGBA15);
    C2N(B_CMAP8);
    default:
        return "Unknown!";
    };

#undef C2N
};

glview_direct_info::glview_direct_info()
{
    // TODO: See direct_window_data() in app_server's ServerWindow.cpp
    direct_info = (direct_buffer_info*)calloc(1, DIRECT_BUFFER_INFO_AREA_SIZE);
    direct_connected = false;
    enable_direct_mode = false;
}

glview_direct_info::~glview_direct_info()
{
    free(direct_info);
}
