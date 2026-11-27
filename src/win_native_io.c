/* SPDX-License-Identifier: Apache-2.0 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <limits.h>
#include "win_native_io.h"
#include "native_transport.h"

/* This adapter has one serialized owner. Stop and bitrate requests are the
 * only cross-thread inputs; their caller-owned storage must outlive destroy.
 * No locks, worker callbacks, global timer-resolution change or streaming heap. */
typedef struct {
    OVERLAPPED ov;
    int active, completed;
    DWORD bytes, error;
} native_slot;
enum native_operation { NATIVE_IOCTL, NATIVE_READ, NATIVE_WRITE };
struct wl_win_native_io {
    wchar_t *path;
    HANDLE handles[2], stop, timer;
    int own_stop;
    native_slot operations[2], monitor;
    uint8_t monitor_buffer[OL_MAX_PACKET];
    unsigned out_mtu[2], in_mtu[2];
    int monitor_armed, clock_started, media_written, media_finished;
    int wait_pending, clock_paused;
    uint64_t pending_offset;
    LARGE_INTEGER pause_started;
    LARGE_INTEGER frequency, anchor, last_media_completion;
    uint64_t last_offset;
    unsigned clock_rate;
    volatile LONG *requested;
    DWORD last_error;
    /* Raw timestamps from the preceding packet in this clock epoch. Reuse the
     * QPC calls already required by the wait/write path. Convert only on miss. */
    LONGLONG previous_target, previous_release, previous_write_start;
    int previous_release_valid, previous_write_valid;
    wl_win_native_timing timing;
};
static const GUID native_interface = OL_NATIVE_INTERFACE_GUID;
_Static_assert(sizeof(ol_native_status)==64,"native status ABI");

static void timing_increment(uint64_t *counter) {
    if(*counter!=UINT64_MAX)++*counter;
}
static uint64_t timing_microseconds(LONGLONG ticks,LONGLONG frequency) {
    long double value;
    if(ticks<=0 || frequency<=0)return 0;
    value=(long double)ticks*1000000.0L/(long double)frequency;
    return value>=(long double)UINT64_MAX?UINT64_MAX:(uint64_t)value;
}
static DWORD timing_io_completion(wl_win_native_io *io,DWORD error) {
    if(error==ERROR_TIMEOUT || error==ERROR_SEM_TIMEOUT) {
        timing_increment(&io->timing.io_completion_timeout_errors);
        io->timing.last_timeout_source=WL_WIN_TIMEOUT_IO_COMPLETION;
    }
    return error;
}
typedef HANDLE (WINAPI *native_timer_create_fn)(LPSECURITY_ATTRIBUTES,LPCWSTR,DWORD,DWORD);
static HANDLE create_media_timer(wl_win_native_timing *timing,native_timer_create_fn create_timer) {
    HANDLE timer=create_timer(NULL,NULL,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                              SYNCHRONIZE|TIMER_MODIFY_STATE);
    if(timer){timing->high_resolution_timer=1;return timer;}
    timing->high_resolution_timer_error=GetLastError();
    if(timing->high_resolution_timer_error!=ERROR_INVALID_PARAMETER) {
        SetLastError(timing->high_resolution_timer_error);return NULL;
    }
    /* Unsupported flag only: same unnamed auto-reset ordinary timer behavior.
     * Other allocation/security failures are never hidden by a fallback. */
    timing->timer_fallback_used=1;
    return create_timer(NULL,NULL,0,SYNCHRONIZE|TIMER_MODIFY_STATE);
}
static void timing_pacing_observation(wl_win_native_timing *timing,uint64_t late_us,int after_timer_wake) {
    if(late_us>timing->peak_pacing_lateness_us)timing->peak_pacing_lateness_us=late_us;
    if(after_timer_wake) {
        timing_increment(&timing->pacing_timer_wake_samples);
        if(late_us>timing->peak_timer_wake_lateness_us)timing->peak_timer_wake_lateness_us=late_us;
    } else if(late_us>timing->peak_before_wait_lateness_us)timing->peak_before_wait_lateness_us=late_us;
}
static void record_pacing_miss(wl_win_native_io *io, LONGLONG target,
                               LONGLONG first_check, LONGLONG now, int timer_woke) {
    wl_win_pacing_miss *miss = &io->timing.last_miss;
    LONGLONG frequency = io->frequency.QuadPart;
    LONGLONG completed = io->last_media_completion.QuadPart;
    memset(miss, 0, sizeof(*miss));
    miss->sample_rate = io->clock_rate;
    miss->after_timer_wake = timer_woke;
    miss->lateness_us = timing_microseconds(now - target, frequency);
    miss->first_check_to_miss_us = timing_microseconds(now - first_check, frequency);
    if (!io->previous_write_valid || first_check < completed) return;

    miss->previous_packet_valid = 1;
    miss->previous_offset = io->last_offset;
    miss->previous_lateness_us = timing_microseconds(io->previous_release - io->previous_target, frequency);
    miss->release_to_write_us = timing_microseconds(io->previous_write_start - io->previous_release, frequency);
    miss->write_us = timing_microseconds(completed - io->previous_write_start, frequency);
    miss->completion_to_first_check_us = timing_microseconds(first_check - completed, frequency);
}

static DWORD slot_finish(HANDLE file,native_slot *slot,int wait) {
    if(slot->completed)return slot->error;
    if(!GetOverlappedResult(file,&slot->ov,&slot->bytes,wait?TRUE:FALSE)) {
        DWORD error=GetLastError();
        if(error==ERROR_IO_INCOMPLETE)return error;
        slot->error=error;
    } else slot->error=ERROR_SUCCESS;
    slot->active=0;slot->completed=1;return slot->error;
}
static void slot_cancel_drain(HANDLE file,native_slot *slot) {
    if(!slot->active)return;
    /* ERROR_NOT_FOUND is a normal completion/cancel race. Even other cancel
     * errors do not license freeing memory. TRUE waits for actual retirement;
     * an uncooperative lower driver can therefore stall this owner safely.
     * https://learn.microsoft.com/windows/win32/api/ioapiset/nf-ioapiset-cancelioex */
    (void)CancelIoEx(file,&slot->ov);
    (void)slot_finish(file,slot,1);
}
static DWORD slot_begin(HANDLE file,native_slot *slot,enum native_operation op,
                        DWORD code,const void *input,DWORD input_size,
                        void *output,DWORD output_size) {
    BOOL ok;HANDLE event=slot->ov.hEvent;
    if(slot->active)return ERROR_BUSY;
    memset(slot,0,sizeof(*slot));slot->ov.hEvent=event;
    if(!ResetEvent(event))return GetLastError();
    if(op==NATIVE_IOCTL)
        ok=DeviceIoControl(file,code,(void *)input,input_size,output,output_size,&slot->bytes,&slot->ov);
    else if(op==NATIVE_READ)ok=ReadFile(file,output,output_size,&slot->bytes,&slot->ov);
    else ok=WriteFile(file,input,input_size,&slot->bytes,&slot->ov);
    if(!ok) {
        slot->error=GetLastError();
        if(slot->error==ERROR_IO_PENDING){slot->active=1;return ERROR_IO_PENDING;}
    }
    slot->completed=1;
    /* A synchronous completion is already retired, including short/error
     * completions. The explicit signal also supports the persistent monitor. */
    (void)SetEvent(event);return slot->error;
}
static DWORD stopped_error(wl_win_native_io *io) {
    DWORD wait=WaitForSingleObject(io->stop,0);
    if(wait==WAIT_OBJECT_0)return ERROR_OPERATION_ABORTED;
    if(wait==WAIT_FAILED)return GetLastError();
    return ERROR_SUCCESS;
}
static DWORD wait_slot(wl_win_native_io *io,HANDLE file,native_slot *slot,
                       DWORD timeout,HANDLE peer_event) {
    HANDLE events[3];DWORD count=0,wait,error;
    events[count++]=io->stop;
    if(peer_event)events[count++]=peer_event;
    events[count++]=slot->ov.hEvent;
    wait=WaitForMultipleObjects(count,events,FALSE,timeout);
    if(wait==WAIT_OBJECT_0)error=ERROR_OPERATION_ABORTED;
    else if(peer_event && wait==WAIT_OBJECT_0+1)error=ERROR_CONNECTION_ABORTED;
    else if(wait==WAIT_OBJECT_0+count-1) {
        error=slot_finish(file,slot,0);
        if(error!=ERROR_IO_INCOMPLETE)return timing_io_completion(io,error);
    } else if(wait==WAIT_TIMEOUT) {
        timing_increment(&io->timing.io_wait_timeouts);
        io->timing.last_timeout_source=WL_WIN_TIMEOUT_IO_WAIT;
        error=ERROR_TIMEOUT;
    } else error=wait==WAIT_FAILED?GetLastError():ERROR_GEN_FAILURE;
    slot_cancel_drain(file,slot);return error;
}
/* The same implementation is exercised by owned named pipes in the OS tests. */
static DWORD native_perform(wl_win_native_io *io,HANDLE file,native_slot *slot,
                            enum native_operation op,DWORD code,const void *input,
                            DWORD input_size,void *output,DWORD output_size,
                            DWORD *bytes,DWORD timeout,HANDLE peer_event) {
    DWORD error;*bytes=0;
    if((error=stopped_error(io))!=0)return error;
    if(peer_event && WaitForSingleObject(peer_event,0)==WAIT_OBJECT_0)return ERROR_CONNECTION_ABORTED;
    error=slot_begin(file,slot,op,code,input,input_size,output,output_size);
    if(error==ERROR_IO_PENDING)error=wait_slot(io,file,slot,timeout,peer_event);
    else error=timing_io_completion(io,error);
    *bytes=slot->bytes;
    if(!error)error=stopped_error(io);
    if(!error && peer_event && WaitForSingleObject(peer_event,0)==WAIT_OBJECT_0)error=ERROR_CONNECTION_ABORTED;
    return error;
}
static DWORD exact_write_result(DWORD bytes,size_t expected) {
    return bytes==expected?ERROR_SUCCESS:ERROR_WRITE_FAULT;
}
static int result(wl_win_native_io *io,DWORD error) {
    io->last_error=error;return error?-1:0;
}
static DWORD select_path(unsigned index,wchar_t **chosen) {
    HDEVINFO devices;SP_DEVICE_INTERFACE_DATA item;DWORD needed=0,error=ERROR_SUCCESS;
    SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail=NULL;
    *chosen=NULL;
    devices=SetupDiGetClassDevsW(&native_interface,NULL,NULL,DIGCF_DEVICEINTERFACE|DIGCF_PRESENT);
    if(devices==INVALID_HANDLE_VALUE)return GetLastError();
    memset(&item,0,sizeof(item));item.cbSize=sizeof(item);
    if(!SetupDiEnumDeviceInterfaces(devices,NULL,&native_interface,index,&item)){error=GetLastError();goto done;}
    if(SetupDiGetDeviceInterfaceDetailW(devices,&item,NULL,0,&needed,NULL) ||
       GetLastError()!=ERROR_INSUFFICIENT_BUFFER || needed<sizeof(*detail) || needed>65536) {
        error=ERROR_INVALID_DATA;goto done;
    }
    detail=(SP_DEVICE_INTERFACE_DETAIL_DATA_W *)malloc(needed);
    if(!detail){error=ERROR_NOT_ENOUGH_MEMORY;goto done;}
    memset(detail,0,needed);detail->cbSize=sizeof(*detail);
    if(!SetupDiGetDeviceInterfaceDetailW(devices,&item,detail,needed,NULL,NULL)){error=GetLastError();goto done;}
    {
        size_t offset=(size_t)((uint8_t *)detail->DevicePath-(uint8_t *)detail);
        size_t capacity=(needed-offset)/sizeof(wchar_t),length=0;
        while(length<capacity && detail->DevicePath[length])++length;
        if(length==capacity || !length){error=ERROR_INVALID_DATA;goto done;}
        *chosen=(wchar_t *)malloc((length+1)*sizeof(wchar_t));
        if(!*chosen){error=ERROR_NOT_ENOUGH_MEMORY;goto done;}
        memcpy(*chosen,detail->DevicePath,(length+1)*sizeof(wchar_t));
    }
done:
    free(detail);SetupDiDestroyDeviceInfoList(devices);return error;
}
static DWORD arm_monitor(wl_win_native_io *io) {
    DWORD error;
    if(io->monitor_armed)return ERROR_SUCCESS;
    if(io->handles[WL_SIGNALING]==INVALID_HANDLE_VALUE)return ERROR_INVALID_HANDLE;
    error=slot_begin(io->handles[WL_SIGNALING],&io->monitor,NATIVE_READ,0,NULL,0,
                     io->monitor_buffer,io->in_mtu[WL_SIGNALING]);
    io->monitor_armed=1;
    return error==ERROR_IO_PENDING?ERROR_SUCCESS:timing_io_completion(io,error);
}
/* A completed monitor owns one immutable SDU until native_receive retires it.
 * Readiness is not disconnect: only EOF, bad counts or an OS error fail. */
static int native_poll_control(void *context,unsigned timeout_ms) {
    wl_win_native_io *io=(wl_win_native_io *)context;DWORD wait,error;HANDLE events[2];
    if(!io)return -1;
    if((error=stopped_error(io))!=0 || (error=arm_monitor(io))!=0)return result(io,error);
    events[0]=io->stop;events[1]=io->monitor.ov.hEvent;
    wait=WaitForMultipleObjects(2,events,FALSE,timeout_ms);
    if(wait==WAIT_OBJECT_0)return result(io,ERROR_OPERATION_ABORTED);
    if(wait==WAIT_TIMEOUT)return result(io,ERROR_SUCCESS);
    if(wait==WAIT_FAILED)return result(io,GetLastError());
    error=slot_finish(io->handles[WL_SIGNALING],&io->monitor,0);
    if(error==ERROR_IO_INCOMPLETE)return result(io,ERROR_SUCCESS);
    error=timing_io_completion(io,error);
    if(!error && !io->monitor.bytes)error=ERROR_CONNECTION_ABORTED;
    if(!error && (io->monitor.bytes>io->in_mtu[WL_SIGNALING] || io->monitor.bytes>OL_MAX_PACKET))
        error=ERROR_INVALID_DATA;
    if(!error)error=stopped_error(io);
    if(error)return result(io,error);
    io->last_error=ERROR_SUCCESS;return WL_PLAY_IO_CONTROL;
}
static DWORD monitor_error(wl_win_native_io *io) {
    return native_poll_control(io,0)<0?io->last_error:ERROR_SUCCESS;
}
static int native_pause_clock(void *context,int paused) {
    wl_win_native_io *io=(wl_win_native_io *)context;LARGE_INTEGER now;LONGLONG elapsed;DWORD error;
    if(!io)return -1;
    if(paused!=0 && paused!=1)return result(io,ERROR_INVALID_PARAMETER);
    if((error=stopped_error(io))!=0)return result(io,error);
    if(paused==io->clock_paused)return result(io,ERROR_SUCCESS);
    if(!QueryPerformanceCounter(&now))return result(io,ERROR_GEN_FAILURE);
    io->previous_write_valid=0;
    io->previous_release_valid=0;
    if(paused) {io->pause_started=now;io->clock_paused=1;return result(io,ERROR_SUCCESS);}
    if(now.QuadPart<io->pause_started.QuadPart)return result(io,ERROR_INVALID_DATA);
    elapsed=now.QuadPart-io->pause_started.QuadPart;
    if(io->clock_started && (io->anchor.QuadPart<0 || io->anchor.QuadPart>LLONG_MAX-elapsed))
        return result(io,ERROR_ARITHMETIC_OVERFLOW);
    if(io->media_written && (io->last_media_completion.QuadPart<0 ||
       io->last_media_completion.QuadPart>LLONG_MAX-elapsed))return result(io,ERROR_ARITHMETIC_OVERFLOW);
    if(io->clock_started)io->anchor.QuadPart+=elapsed;
    if(io->media_written)io->last_media_completion.QuadPart+=elapsed;
    io->clock_paused=0;return result(io,ERROR_SUCCESS);
}
static int native_open(void *context,unsigned channel,unsigned *out_mtu,unsigned *in_mtu) {
    wl_win_native_io *io=(wl_win_native_io *)context;DWORD error,bytes;
    ol_native_request request={sizeof(request),OL_NATIVE_ABI};ol_native_status status;
    if(!io || channel>WL_MEDIA || !out_mtu || !in_mtu)return io?result(io,ERROR_INVALID_PARAMETER):-1;
    if(io->handles[channel]!=INVALID_HANDLE_VALUE ||
       (channel==WL_MEDIA && io->handles[WL_SIGNALING]==INVALID_HANDLE_VALUE))return result(io,ERROR_INVALID_STATE);
    if((error=stopped_error(io))!=0)return result(io,error);
    io->handles[channel]=CreateFileW(io->path,GENERIC_READ|GENERIC_WRITE,
         FILE_SHARE_READ|FILE_SHARE_WRITE,NULL,OPEN_EXISTING,FILE_FLAG_OVERLAPPED,NULL);
    if(io->handles[channel]==INVALID_HANDLE_VALUE)return result(io,GetLastError());
    error=native_perform(io,io->handles[channel],&io->operations[channel],NATIVE_IOCTL,
          OL_IOCTL_CONNECT,&request,sizeof(request),NULL,0,&bytes,15000,NULL);
    if(!error && bytes)error=ERROR_INVALID_DATA;
    memset(&status,0,sizeof(status));
    if(!error)error=native_perform(io,io->handles[channel],&io->operations[channel],NATIVE_IOCTL,
          OL_IOCTL_QUERY,&request,sizeof(request),&status,sizeof(status),&bytes,5000,NULL);
    if(!error && (bytes!=sizeof(status) || status.size!=sizeof(status) || status.version!=OL_NATIVE_ABI ||
         status.connection_state!=OL_STATE_OPEN || status.max_packet!=OL_MAX_PACKET ||
         status.max_channels!=OL_MAX_CHANNELS || status.outbound_mtu<48 || status.outbound_mtu>OL_MAX_PACKET ||
         status.inbound_mtu<48 || status.inbound_mtu>OL_MAX_PACKET))error=ERROR_INVALID_DATA;
    if(error) {
        slot_cancel_drain(io->handles[channel],&io->operations[channel]);
        CloseHandle(io->handles[channel]);io->handles[channel]=INVALID_HANDLE_VALUE;
        return result(io,error);
    }
    io->out_mtu[channel]=status.outbound_mtu;io->in_mtu[channel]=status.inbound_mtu;
    *out_mtu=status.outbound_mtu;*in_mtu=status.inbound_mtu;
    return result(io,ERROR_SUCCESS);
}
static int native_send(void *context,unsigned channel,const uint8_t *packet,size_t length,unsigned timeout) {
    wl_win_native_io *io=(wl_win_native_io *)context;DWORD bytes,error;
    LARGE_INTEGER started={0},ended={0};int have_start=0,have_end=0;
    if(!io || channel>WL_MEDIA || !packet || !length || length>OL_MAX_PACKET)return io?result(io,ERROR_INVALID_PARAMETER):-1;
    if(io->handles[channel]==INVALID_HANDLE_VALUE)return result(io,ERROR_INVALID_HANDLE);
    if(length>io->out_mtu[channel])return result(io,ERROR_BAD_LENGTH);
    if(channel==WL_MEDIA) {
        if(io->media_finished || io->clock_paused)return result(io,ERROR_INVALID_STATE);
        if((error=monitor_error(io))!=0)return result(io,error);
        /* Finish one bounded in-flight write before dispatching peer control.
         * Cancelling on signaling readiness would make successful delivery
         * ambiguous and a subsequent retry could duplicate audio. */
    }
    if(channel==WL_MEDIA) {
        timing_increment(&io->timing.media_write_calls);
        have_start=QueryPerformanceCounter(&started)!=0;
    }
    error=native_perform(io,io->handles[channel],&io->operations[channel],NATIVE_WRITE,
          0,packet,(DWORD)length,NULL,0,&bytes,timeout,NULL);
    if(!error)error=exact_write_result(bytes,length);
    if(channel==WL_MEDIA) {
        if(!error) {
            if(!QueryPerformanceCounter(&io->last_media_completion))error=ERROR_GEN_FAILURE;
            else {io->media_written=1;ended=io->last_media_completion;have_end=1;}
        } else have_end=QueryPerformanceCounter(&ended)!=0;
        /* Includes OS wait and any cancellation drain, not just radio service.
         * The successful completion QPC was already required by sender drain. */
        io->previous_write_valid = 0;
        if (!error && have_start && have_end && io->previous_release_valid &&
            started.QuadPart >= io->previous_release && ended.QuadPart >= started.QuadPart) {
            io->previous_write_start = started.QuadPart;
            io->previous_write_valid = 1;
        }
        io->previous_release_valid = 0;
        if(have_start && have_end && started.QuadPart>=0 && ended.QuadPart>=started.QuadPart) {
            uint64_t elapsed=timing_microseconds(ended.QuadPart-started.QuadPart,io->frequency.QuadPart);
            timing_increment(&io->timing.media_write_timing_samples);
            if(elapsed>io->timing.max_media_write_us)io->timing.max_media_write_us=elapsed;
        }
    }
    return result(io,error);
}
static int native_receive(void *context,unsigned channel,uint8_t *packet,size_t capacity,size_t *length,unsigned timeout) {
    wl_win_native_io *io=(wl_win_native_io *)context;DWORD bytes=0,error;
    if(length)*length=0;
    if(!io || channel>WL_MEDIA || !packet || !length)return io?result(io,ERROR_INVALID_PARAMETER):-1;
    if(io->handles[channel]==INVALID_HANDLE_VALUE)return result(io,ERROR_INVALID_HANDLE);
    /* Refuse a too-small buffer rather than silently truncate an L2CAP SDU. */
    if(capacity<io->in_mtu[channel])return result(io,ERROR_INSUFFICIENT_BUFFER);
    if(channel==WL_SIGNALING && io->monitor_armed) {
        error=stopped_error(io);
        if(!error)error=wait_slot(io,io->handles[channel],&io->monitor,timeout,NULL);
        else slot_cancel_drain(io->handles[channel],&io->monitor);
        bytes=io->monitor.bytes;io->monitor_armed=0;
        if(!error)error=stopped_error(io);
        if(!error && bytes && bytes<=io->in_mtu[channel] && bytes<=OL_MAX_PACKET)
            memcpy(packet,io->monitor_buffer,bytes);
    } else error=native_perform(io,io->handles[channel],&io->operations[channel],NATIVE_READ,
                 0,NULL,0,packet,io->in_mtu[channel],&bytes,timeout,NULL);
    if(!error && (!bytes || bytes>io->in_mtu[channel] || bytes>OL_MAX_PACKET))error=ERROR_INVALID_DATA;
    if(!error)*length=bytes;
    return result(io,error);
}
static DWORD clock_target(wl_win_native_io *io,uint64_t offset,unsigned rate,LONGLONG *target) {
    uint64_t seconds=offset/rate,remainder=offset%rate;
    uint64_t frequency=(uint64_t)io->frequency.QuadPart,whole,fraction;
    if(seconds>(uint64_t)LLONG_MAX/frequency || remainder>UINT64_MAX/frequency)return ERROR_ARITHMETIC_OVERFLOW;
    whole=seconds*frequency;fraction=remainder*frequency/rate;
    if(whole>(uint64_t)LLONG_MAX-fraction || whole+fraction>(uint64_t)LLONG_MAX-(uint64_t)io->anchor.QuadPart)
        return ERROR_ARITHMETIC_OVERFLOW;
    *target=io->anchor.QuadPart+(LONGLONG)(whole+fraction);return ERROR_SUCCESS;
}
static int native_wait_samples(void *context,uint64_t offset,unsigned rate) {
    wl_win_native_io *io=(wl_win_native_io *)context;LARGE_INTEGER now,due;LONGLONG target;DWORD error,wait;int control,timer_woke=0;
    LONGLONG first_check=0;
    HANDLE events[3];
    if(!io || (rate!=44100 && rate!=48000 && rate!=88200 && rate!=96000))return io?result(io,ERROR_INVALID_PARAMETER):-1;
    if((error=stopped_error(io))!=0)return result(io,error);
    if(io->clock_paused || io->media_finished)return result(io,ERROR_INVALID_STATE);
    if(io->wait_pending && offset!=io->pending_offset)return result(io,ERROR_INVALID_PARAMETER);
    if(!io->clock_started) {
        if(offset!=0)return result(io,ERROR_INVALID_PARAMETER);
        if(!QueryPerformanceCounter(&io->anchor))return result(io,ERROR_GEN_FAILURE);
        io->clock_started=1;io->clock_rate=rate;io->last_offset=0;
    } else if(rate!=io->clock_rate || (!io->wait_pending && offset<=io->last_offset))return result(io,ERROR_INVALID_PARAMETER);
    io->wait_pending=1;io->pending_offset=offset;
    control=native_poll_control(io,0);if(control)return control;
    if((error=clock_target(io,offset,rate,&target))!=0)return result(io,error);
    events[0]=io->stop;events[1]=io->monitor.ov.hEvent;events[2]=io->timer;
    for(;;) {
        long double remaining;
        control=native_poll_control(io,0);if(control)return control;
        if(!QueryPerformanceCounter(&now))return result(io,ERROR_GEN_FAILURE);
        if(!timer_woke)first_check=now.QuadPart;
        /* Reuse this deadline QPC. A wake observation includes the intervening
         * stop/control poll and scheduling delay; it is not a kernel timer stamp. */
        timing_pacing_observation(&io->timing,now.QuadPart>=target?
            timing_microseconds(now.QuadPart-target,io->frequency.QuadPart):0,timer_woke);
        if(now.QuadPart>=target) {
            if((long double)(now.QuadPart-target)*1000.0L>
               (long double)io->frequency.QuadPart*WL_WIN_NATIVE_MAX_LATENESS_MS) {
                timing_increment(&io->timing.pacing_deadline_misses);
                timing_increment(timer_woke?&io->timing.pacing_misses_after_timer_wake:
                    &io->timing.pacing_misses_before_timer_wait);
                record_pacing_miss(io, target, first_check, now.QuadPart, timer_woke);
                io->timing.last_pacing_miss_offset=offset;
                io->timing.last_timeout_source=WL_WIN_TIMEOUT_PACING;
                return result(io,ERROR_TIMEOUT);
            }
            io->previous_target = target;
            io->previous_release = now.QuadPart;
            io->previous_release_valid = 1;
            io->previous_write_valid = 0;
            io->last_offset=offset;io->wait_pending=0;return result(io,ERROR_SUCCESS);
        }
        remaining=(long double)(target-now.QuadPart)*10000000.0L/(long double)io->frequency.QuadPart;
        if(remaining>=(long double)LLONG_MAX-1)return result(io,ERROR_ARITHMETIC_OVERFLOW);
        due.QuadPart=-(LONGLONG)(remaining+1.0L);
        if(!SetWaitableTimer(io->timer,&due,0,NULL,NULL,FALSE))return result(io,GetLastError());
        wait=WaitForMultipleObjects(3,events,FALSE,INFINITE);
        if(wait==WAIT_OBJECT_0)return result(io,ERROR_OPERATION_ABORTED);
        if(wait==WAIT_OBJECT_0+1) {
            control=native_poll_control(io,0);if(control)return control;
            return result(io,ERROR_GEN_FAILURE);
        }
        if(wait!=WAIT_OBJECT_0+2)return result(io,wait==WAIT_FAILED?GetLastError():ERROR_GEN_FAILURE);
        timer_woke=1;
        /* Recheck the absolute QPC deadline after every timer wake; rounding
         * never turns into an active spin or changes the source sample clock. */
    }
}
/* Ceiling conversion is used only for the terminal sender drain. It never
 * shortens either the absolute encoded duration or the duration measured from
 * the final successful write completion. This is not a receiver playout ACK. */
static DWORD terminal_target(LONGLONG anchor,uint64_t samples,unsigned rate,
                             LONGLONG frequency,LONGLONG *target) {
    uint64_t seconds,remainder,whole,product,fraction;
    if(anchor<0 || frequency<=0 || !rate)return ERROR_INVALID_PARAMETER;
    seconds=samples/rate;remainder=samples%rate;
    if(seconds>(uint64_t)LLONG_MAX/(uint64_t)frequency ||
       remainder>UINT64_MAX/(uint64_t)frequency)return ERROR_ARITHMETIC_OVERFLOW;
    whole=seconds*(uint64_t)frequency;product=remainder*(uint64_t)frequency;
    fraction=product/rate+(product%rate!=0);
    if(fraction>(uint64_t)LLONG_MAX-whole ||
       whole+fraction>(uint64_t)(LLONG_MAX-anchor))return ERROR_ARITHMETIC_OVERFLOW;
    *target=anchor+(LONGLONG)(whole+fraction);return ERROR_SUCCESS;
}
static int native_finish_media(void *context,uint64_t end_offset,
                               unsigned final_packet_samples,unsigned rate) {
    wl_win_native_io *io=(wl_win_native_io *)context;
    LARGE_INTEGER now,due;LONGLONG target,completion_target;DWORD error,wait;int control;
    HANDLE events[3];
    if(!io || (rate!=44100 && rate!=48000 && rate!=88200 && rate!=96000))
        return io?result(io,ERROR_INVALID_PARAMETER):-1;
    if((error=stopped_error(io))!=0)return result(io,error);
    if(io->media_finished || io->clock_paused)return result(io,ERROR_INVALID_STATE);
    if(!io->media_written) {
        if(end_offset || final_packet_samples || io->clock_started)return result(io,ERROR_INVALID_STATE);
        io->media_finished=1;return result(io,ERROR_SUCCESS);
    }
    if(!io->clock_started || rate!=io->clock_rate || !final_packet_samples ||
       final_packet_samples>15u*256u || end_offset<=io->last_offset ||
       end_offset-io->last_offset!=final_packet_samples ||
       io->handles[WL_MEDIA]==INVALID_HANDLE_VALUE)return result(io,ERROR_INVALID_PARAMETER);
    if((error=terminal_target(io->anchor.QuadPart,end_offset,rate,io->frequency.QuadPart,&target))!=0 ||
       (error=terminal_target(io->last_media_completion.QuadPart,final_packet_samples,rate,
                              io->frequency.QuadPart,&completion_target))!=0)return result(io,error);
    if(completion_target>target)target=completion_target;
    control=native_poll_control(io,0);if(control)return control;
    events[0]=io->stop;events[1]=io->monitor.ov.hEvent;events[2]=io->timer;
    for(;;) {
        long double remaining;
        control=native_poll_control(io,0);if(control)return control;
        if(!QueryPerformanceCounter(&now))return result(io,ERROR_GEN_FAILURE);
        if(now.QuadPart>=target){io->media_finished=1;return result(io,ERROR_SUCCESS);}
        remaining=(long double)(target-now.QuadPart)*10000000.0L/(long double)io->frequency.QuadPart;
        if(remaining>=(long double)LLONG_MAX-1)return result(io,ERROR_ARITHMETIC_OVERFLOW);
        due.QuadPart=-(LONGLONG)(remaining+1.0L);
        if(!SetWaitableTimer(io->timer,&due,0,NULL,NULL,FALSE))return result(io,GetLastError());
        wait=WaitForMultipleObjects(3,events,FALSE,INFINITE);
        if(wait==WAIT_OBJECT_0)return result(io,ERROR_OPERATION_ABORTED);
        if(wait==WAIT_OBJECT_0+1) {
            control=native_poll_control(io,0);if(control)return control;
            return result(io,ERROR_GEN_FAILURE);
        }
        if(wait!=WAIT_OBJECT_0+2)return result(io,wait==WAIT_FAILED?GetLastError():ERROR_GEN_FAILURE);
    }
}
static int native_stopped(void *context) {
    wl_win_native_io *io=(wl_win_native_io *)context;DWORD error;
    if(!io)return 1;
    error=stopped_error(io);if(error)io->last_error=error;return error!=0;
}
static uint64_t native_now_ms(void *context) {
    (void)context;return (uint64_t)GetTickCount64();
}
static unsigned native_requested(void *context) {
    wl_win_native_io *io=(wl_win_native_io *)context;
    return io && io->requested?(unsigned)InterlockedExchange(io->requested,0):0;
}
static void native_close(void *context,unsigned channel) {
    wl_win_native_io *io=(wl_win_native_io *)context;
    if(!io || channel>WL_MEDIA)return;
    /* Idempotent and defensive even if a caller forgets portable close order. */
    if(channel==WL_SIGNALING && io->handles[WL_MEDIA]!=INVALID_HANDLE_VALUE)native_close(io,WL_MEDIA);
    if(channel==WL_SIGNALING && io->monitor_armed) {
        slot_cancel_drain(io->handles[channel],&io->monitor);io->monitor_armed=0;
    }
    if(io->handles[channel]!=INVALID_HANDLE_VALUE) {
        slot_cancel_drain(io->handles[channel],&io->operations[channel]);
        CloseHandle(io->handles[channel]);io->handles[channel]=INVALID_HANDLE_VALUE;
    }
    if(channel==WL_MEDIA) {
        io->previous_write_valid = 0;
        io->previous_release_valid = 0;
        (void)CancelWaitableTimer(io->timer);io->clock_started=0;io->last_offset=0;io->media_written=0;io->media_finished=0;io->wait_pending=0;io->clock_paused=0;}
    io->out_mtu[channel]=io->in_mtu[channel]=0;
}
wl_win_native_io *wl_win_native_create(unsigned index,const wchar_t *path,HANDLE stop,volatile LONG *requested) {
    wl_win_native_io *io;DWORD error=ERROR_SUCCESS;
    if(index>15){SetLastError(ERROR_INVALID_PARAMETER);return NULL;}
    io=(wl_win_native_io *)calloc(1,sizeof(*io));
    if(!io){SetLastError(ERROR_NOT_ENOUGH_MEMORY);return NULL;}
    io->handles[0]=io->handles[1]=INVALID_HANDLE_VALUE;io->stop=stop;io->requested=requested;
    if(path) {
        size_t length=0;while(length<32768 && path[length])++length;
        if(!length || length==32768){error=ERROR_INVALID_PARAMETER;goto failed;}
        io->path=(wchar_t *)malloc((length+1)*sizeof(wchar_t));
        if(!io->path){error=ERROR_NOT_ENOUGH_MEMORY;goto failed;}
        memcpy(io->path,path,(length+1)*sizeof(wchar_t));
    } else if((error=select_path(index,&io->path))!=0)goto failed;
    if(!io->stop){io->stop=CreateEventW(NULL,TRUE,FALSE,NULL);io->own_stop=1;}
    if(!io->stop){error=GetLastError();goto failed;}
    for(unsigned i=0;i<2;++i) {
        io->operations[i].ov.hEvent=CreateEventW(NULL,TRUE,FALSE,NULL);
        if(!io->operations[i].ov.hEvent){error=GetLastError();goto failed;}
    }
    io->monitor.ov.hEvent=CreateEventW(NULL,TRUE,FALSE,NULL);
    if(!io->monitor.ov.hEvent){error=GetLastError();goto failed;}
    io->timer=create_media_timer(&io->timing,CreateWaitableTimerExW);
    if(!io->timer){error=GetLastError();goto failed;}
    if(!QueryPerformanceFrequency(&io->frequency) || io->frequency.QuadPart<=0){error=ERROR_GEN_FAILURE;goto failed;}
    return io;
failed:
    wl_win_native_destroy(io);SetLastError(error);return NULL;
}
void wl_win_native_bind(wl_win_native_io *io,wl_playback_io *out) {
    if(!out)return;
    memset(out,0,sizeof(*out));if(!io)return;
    out->context=io;out->open=native_open;out->send=native_send;out->receive=native_receive;
    out->wait_samples=native_wait_samples;out->finish_media=native_finish_media;out->stopped=native_stopped;
    out->requested_bitrate=native_requested;out->close=native_close;out->now_ms=native_now_ms;
    out->poll_control=native_poll_control;out->pause_clock=native_pause_clock;
}
void wl_win_native_destroy(wl_win_native_io *io) {
    if(!io)return;
    native_close(io,WL_MEDIA);native_close(io,WL_SIGNALING);
    for(unsigned i=0;i<2;++i)if(io->operations[i].ov.hEvent)CloseHandle(io->operations[i].ov.hEvent);
    if(io->monitor.ov.hEvent)CloseHandle(io->monitor.ov.hEvent);
    if(io->timer)CloseHandle(io->timer);
    if(io->own_stop && io->stop)CloseHandle(io->stop);
    free(io->path);free(io);
}
DWORD wl_win_native_last_error(const wl_win_native_io *io) {return io?io->last_error:ERROR_INVALID_PARAMETER;}
int wl_win_native_get_timing(const wl_win_native_io *io,wl_win_native_timing *out) {
    if(!out)return -1;
    memset(out,0,sizeof(*out));
    if(!io)return -1;
    *out=io->timing;return 0;
}
int wl_win_native_retryable_error(DWORD error) {
    switch(error) {
    /* STATUS_CONNECTION_DISCONNECTED maps to ERROR_NETNAME_DELETED on Windows.
     * A cancelled transfer (995) does not identify who caused cancellation. */
    case ERROR_NETNAME_DELETED:
    case ERROR_CONNECTION_ABORTED:
    case ERROR_CONNECTION_INVALID:
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
    case ERROR_PIPE_NOT_CONNECTED: return 1;
    default: return 0;
    }
}
#endif
