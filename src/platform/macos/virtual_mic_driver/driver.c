/**
 * @file src/platform/macos/virtual_mic_driver/driver.c
 * @brief CoreAudio AudioServerPlugIn exposing the Sunshine virtual microphone.
 *
 * The plugin publishes a visible input device and a hidden output device that share one clock.
 * Audio mixed into the hidden feed device is looped back to the input device.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

#include "src/platform/macos/virtual_mic_ids.h"

#define VMIC_ZERO_TIMESTAMP_PERIOD 512
#define VMIC_RING_FRAMES 9600
#define VMIC_CLOCK_DOMAIN 0x53554E53  // 'SUNS'

enum {
  kObjectID_PlugIn = kAudioObjectPlugInObject,
  kObjectID_Mic,
  kObjectID_MicStream,
  kObjectID_Feed,
  kObjectID_FeedStream,
};

typedef struct {
  AudioObjectID device;
  AudioObjectID stream;
  CFStringRef uid;
  CFStringRef name;
  bool is_input;
  UInt32 is_hidden;
  UInt32 terminal_type;
} vmic_device_t;

static const vmic_device_t g_devices[] = {
  {kObjectID_Mic, kObjectID_MicStream, CFSTR(SUNSHINE_VMIC_DEVICE_UID), CFSTR(SUNSHINE_VMIC_DEVICE_NAME), true, 0, kAudioStreamTerminalTypeMicrophone},
  {kObjectID_Feed, kObjectID_FeedStream, CFSTR(SUNSHINE_VMIC_FEED_UID), CFSTR(SUNSHINE_VMIC_FEED_NAME), false, 1, kAudioStreamTerminalTypeLine},
};

#define VMIC_DEVICE_COUNT (sizeof(g_devices) / sizeof(g_devices[0]))

static const vmic_device_t *const g_mic = &g_devices[0];

static CFStringRef const g_manufacturer = CFSTR("LizardByte");
static CFStringRef const g_model_uid = CFSTR(SUNSHINE_VMIC_BUNDLE_ID ".Model");

static const AudioStreamBasicDescription g_stream_format = {
  .mSampleRate = SUNSHINE_VMIC_SAMPLE_RATE,
  .mFormatID = kAudioFormatLinearPCM,
  .mFormatFlags = kAudioFormatFlagsNativeFloatPacked,
  .mBytesPerPacket = sizeof(Float32) * SUNSHINE_VMIC_CHANNELS,
  .mFramesPerPacket = 1,
  .mBytesPerFrame = sizeof(Float32) * SUNSHINE_VMIC_CHANNELS,
  .mChannelsPerFrame = SUNSHINE_VMIC_CHANNELS,
  .mBitsPerChannel = sizeof(Float32) * 8,
};

static _Atomic ULONG g_ref_count = 0;

static pthread_mutex_t g_state_mutex = PTHREAD_MUTEX_INITIALIZER;
static UInt32 g_io_running[VMIC_DEVICE_COUNT];
static _Atomic UInt64 g_clock_anchor = 0;
static Float64 g_host_ticks_per_period = 0;

// Single producer (feed WriteMix) and single consumer (mic ReadInput); indices increase monotonically.
static Float32 g_ring[VMIC_RING_FRAMES];
static _Atomic UInt64 g_ring_write = 0;
static _Atomic UInt64 g_ring_read = 0;

static void ring_copy_in(UInt64 position, const Float32 *source, UInt32 frames) {
  const UInt32 offset = (UInt32) (position % VMIC_RING_FRAMES);
  const UInt32 first = frames < VMIC_RING_FRAMES - offset ? frames : VMIC_RING_FRAMES - offset;
  memcpy(g_ring + offset, source, first * sizeof(Float32));
  memcpy(g_ring, source + first, (frames - first) * sizeof(Float32));
}

static void ring_copy_out(UInt64 position, Float32 *destination, UInt32 frames) {
  const UInt32 offset = (UInt32) (position % VMIC_RING_FRAMES);
  const UInt32 first = frames < VMIC_RING_FRAMES - offset ? frames : VMIC_RING_FRAMES - offset;
  memcpy(destination, g_ring + offset, first * sizeof(Float32));
  memcpy(destination + first, g_ring, (frames - first) * sizeof(Float32));
}

static void ring_write(const Float32 *source, UInt32 frames) {
  const UInt64 write = atomic_load_explicit(&g_ring_write, memory_order_relaxed);
  const UInt64 read = atomic_load_explicit(&g_ring_read, memory_order_acquire);
  const UInt64 space = VMIC_RING_FRAMES - (write - read);
  const UInt32 count = frames < space ? frames : (UInt32) space;
  ring_copy_in(write, source, count);
  atomic_store_explicit(&g_ring_write, write + count, memory_order_release);
}

static void ring_read(Float32 *destination, UInt32 frames) {
  const UInt64 read = atomic_load_explicit(&g_ring_read, memory_order_relaxed);
  const UInt64 write = atomic_load_explicit(&g_ring_write, memory_order_acquire);
  const UInt64 available = write - read;
  const UInt32 count = frames < available ? frames : (UInt32) available;
  ring_copy_out(read, destination, count);
  memset(destination + count, 0, (frames - count) * sizeof(Float32));
  atomic_store_explicit(&g_ring_read, read + count, memory_order_release);
}

// Consumer-side operation: called only while the mic has no running IO.
static void ring_discard_pending(void) {
  atomic_store_explicit(&g_ring_read, atomic_load_explicit(&g_ring_write, memory_order_acquire), memory_order_release);
}

static const vmic_device_t *device_for_object(AudioObjectID object) {
  for (size_t i = 0; i < VMIC_DEVICE_COUNT; ++i) {
    if (g_devices[i].device == object) {
      return &g_devices[i];
    }
  }
  return NULL;
}

static const vmic_device_t *device_for_stream(AudioObjectID object) {
  for (size_t i = 0; i < VMIC_DEVICE_COUNT; ++i) {
    if (g_devices[i].stream == object) {
      return &g_devices[i];
    }
  }
  return NULL;
}

static size_t device_index(const vmic_device_t *device) {
  return (size_t) (device - g_devices);
}

static bool device_has_scope(const vmic_device_t *device, AudioObjectPropertyScope scope) {
  return scope == kAudioObjectPropertyScopeGlobal || (scope == kAudioObjectPropertyScopeInput) == device->is_input;
}

static UInt32 device_io_running(const vmic_device_t *device) {
  pthread_mutex_lock(&g_state_mutex);
  const UInt32 running = g_io_running[device_index(device)];
  pthread_mutex_unlock(&g_state_mutex);
  return running;
}

/**
 * Writes a fixed-size property value, or reports its size when @p out_data is NULL.
 */
static OSStatus put_value(const void *value, UInt32 size, UInt32 capacity, UInt32 *out_size, void *out_data) {
  *out_size = size;
  if (out_data == NULL) {
    return kAudioHardwareNoError;
  }
  if (capacity < size) {
    return kAudioHardwareBadPropertySizeError;
  }
  memcpy(out_data, value, size);
  return kAudioHardwareNoError;
}

/**
 * Writes as many list items as fit in @p capacity, or reports the full list size when @p out_data is NULL.
 */
static OSStatus put_list(const void *items, UInt32 count, UInt32 item_size, UInt32 capacity, UInt32 *out_size, void *out_data) {
  if (out_data == NULL) {
    *out_size = count * item_size;
    return kAudioHardwareNoError;
  }
  const UInt32 fit = capacity / item_size < count ? capacity / item_size : count;
  if (fit > 0) {
    memcpy(out_data, items, fit * item_size);
  }
  *out_size = fit * item_size;
  return kAudioHardwareNoError;
}

#define PUT_SCALAR(type, value) \
  do { \
    const type scalar_ = (value); \
    return put_value(&scalar_, sizeof(type), capacity, out_size, out_data); \
  } while (0)

static OSStatus plugin_property(const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 capacity, UInt32 *out_size, void *out_data) {
  switch (address->mSelector) {
    case kAudioObjectPropertyBaseClass:
      PUT_SCALAR(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass:
      PUT_SCALAR(AudioClassID, kAudioPlugInClassID);
    case kAudioObjectPropertyOwner:
      PUT_SCALAR(AudioObjectID, kAudioObjectUnknown);
    case kAudioObjectPropertyManufacturer:
      // Constant CFStrings are immortal, so handing them out satisfies the caller-releases contract.
      PUT_SCALAR(CFStringRef, g_manufacturer);
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
      {
        const AudioObjectID devices[] = {kObjectID_Mic, kObjectID_Feed};
        return put_list(devices, VMIC_DEVICE_COUNT, sizeof(AudioObjectID), capacity, out_size, out_data);
      }
    case kAudioPlugInPropertyTranslateUIDToDevice:
      {
        AudioObjectID result = kAudioObjectUnknown;
        if (out_data != NULL) {
          if (qualifier_size != sizeof(CFStringRef) || qualifier == NULL) {
            return kAudioHardwareBadPropertySizeError;
          }
          const CFStringRef uid = *(const CFStringRef *) qualifier;
          for (size_t i = 0; i < VMIC_DEVICE_COUNT; ++i) {
            if (uid != NULL && CFStringCompare(uid, g_devices[i].uid, 0) == kCFCompareEqualTo) {
              result = g_devices[i].device;
            }
          }
        }
        PUT_SCALAR(AudioObjectID, result);
      }
    case kAudioPlugInPropertyResourceBundle:
      PUT_SCALAR(CFStringRef, CFSTR(""));
    default:
      return kAudioHardwareUnknownPropertyError;
  }
}

static OSStatus device_property(const vmic_device_t *device, const AudioObjectPropertyAddress *address, UInt32 capacity, UInt32 *out_size, void *out_data) {
  switch (address->mSelector) {
    case kAudioObjectPropertyBaseClass:
      PUT_SCALAR(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass:
      PUT_SCALAR(AudioClassID, kAudioDeviceClassID);
    case kAudioObjectPropertyOwner:
      PUT_SCALAR(AudioObjectID, kObjectID_PlugIn);
    case kAudioObjectPropertyName:
      PUT_SCALAR(CFStringRef, device->name);
    case kAudioObjectPropertyManufacturer:
      PUT_SCALAR(CFStringRef, g_manufacturer);
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams:
      {
        const UInt32 count = device_has_scope(device, address->mScope) ? 1 : 0;
        return put_list(&device->stream, count, sizeof(AudioObjectID), capacity, out_size, out_data);
      }
    case kAudioObjectPropertyControlList:
      return put_list(NULL, 0, sizeof(AudioObjectID), capacity, out_size, out_data);
    case kAudioDevicePropertyDeviceUID:
      PUT_SCALAR(CFStringRef, device->uid);
    case kAudioDevicePropertyModelUID:
      PUT_SCALAR(CFStringRef, g_model_uid);
    case kAudioDevicePropertyTransportType:
      PUT_SCALAR(UInt32, kAudioDeviceTransportTypeVirtual);
    case kAudioDevicePropertyRelatedDevices:
      return put_list(&device->device, 1, sizeof(AudioObjectID), capacity, out_size, out_data);
    case kAudioDevicePropertyClockDomain:
      PUT_SCALAR(UInt32, VMIC_CLOCK_DOMAIN);
    case kAudioDevicePropertyDeviceIsAlive:
      PUT_SCALAR(UInt32, 1);
    case kAudioDevicePropertyDeviceIsRunning:
      PUT_SCALAR(UInt32, out_data != NULL && device_io_running(device) > 0 ? 1 : 0);
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
      PUT_SCALAR(UInt32, device->is_hidden == 0 && device_has_scope(device, address->mScope) ? 1 : 0);
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
      PUT_SCALAR(UInt32, 0);
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
      PUT_SCALAR(UInt32, 0);
    case kAudioDevicePropertyNominalSampleRate:
      PUT_SCALAR(Float64, SUNSHINE_VMIC_SAMPLE_RATE);
    case kAudioDevicePropertyAvailableNominalSampleRates:
      {
        const AudioValueRange rate = {SUNSHINE_VMIC_SAMPLE_RATE, SUNSHINE_VMIC_SAMPLE_RATE};
        return put_list(&rate, 1, sizeof(rate), capacity, out_size, out_data);
      }
    case kAudioDevicePropertyIsHidden:
      PUT_SCALAR(UInt32, device->is_hidden);
    case kAudioDevicePropertyPreferredChannelsForStereo:
      {
        const UInt32 channels[2] = {1, 1};
        return put_value(channels, sizeof(channels), capacity, out_size, out_data);
      }
    case kAudioDevicePropertyZeroTimeStampPeriod:
      PUT_SCALAR(UInt32, VMIC_ZERO_TIMESTAMP_PERIOD);
    case kAudioDevicePropertyClockIsStable:
      PUT_SCALAR(UInt32, 1);
    default:
      return kAudioHardwareUnknownPropertyError;
  }
}

static OSStatus stream_property(const vmic_device_t *device, const AudioObjectPropertyAddress *address, UInt32 capacity, UInt32 *out_size, void *out_data) {
  switch (address->mSelector) {
    case kAudioObjectPropertyBaseClass:
      PUT_SCALAR(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass:
      PUT_SCALAR(AudioClassID, kAudioStreamClassID);
    case kAudioObjectPropertyOwner:
      PUT_SCALAR(AudioObjectID, device->device);
    case kAudioObjectPropertyOwnedObjects:
      return put_list(NULL, 0, sizeof(AudioObjectID), capacity, out_size, out_data);
    case kAudioStreamPropertyIsActive:
      PUT_SCALAR(UInt32, 1);
    case kAudioStreamPropertyDirection:
      PUT_SCALAR(UInt32, device->is_input ? 1 : 0);
    case kAudioStreamPropertyTerminalType:
      PUT_SCALAR(UInt32, device->terminal_type);
    case kAudioStreamPropertyStartingChannel:
      PUT_SCALAR(UInt32, 1);
    case kAudioStreamPropertyLatency:
      PUT_SCALAR(UInt32, 0);
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
      return put_value(&g_stream_format, sizeof(g_stream_format), capacity, out_size, out_data);
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
      {
        const AudioStreamRangedDescription format = {g_stream_format, {SUNSHINE_VMIC_SAMPLE_RATE, SUNSHINE_VMIC_SAMPLE_RATE}};
        return put_list(&format, 1, sizeof(format), capacity, out_size, out_data);
      }
    default:
      return kAudioHardwareUnknownPropertyError;
  }
}

#undef PUT_SCALAR

/**
 * Resolves a property for any object. With @p out_data NULL it only reports existence and size.
 */
static OSStatus object_property(AudioObjectID object, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 capacity, UInt32 *out_size, void *out_data) {
  if (address == NULL || out_size == NULL) {
    return kAudioHardwareIllegalOperationError;
  }
  if (object == kObjectID_PlugIn) {
    return plugin_property(address, qualifier_size, qualifier, capacity, out_size, out_data);
  }
  const vmic_device_t *device = device_for_object(object);
  if (device != NULL) {
    return device_property(device, address, capacity, out_size, out_data);
  }
  device = device_for_stream(object);
  if (device != NULL) {
    return stream_property(device, address, capacity, out_size, out_data);
  }
  return kAudioHardwareBadObjectError;
}

static HRESULT vmic_query_interface(void *driver, REFIID uuid, LPVOID *out_interface);
static ULONG vmic_add_ref(void *driver);
static ULONG vmic_release(void *driver);
static OSStatus vmic_initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host);
static OSStatus vmic_create_device(AudioServerPlugInDriverRef driver, CFDictionaryRef description, const AudioServerPlugInClientInfo *client_info, AudioObjectID *out_device);
static OSStatus vmic_destroy_device(AudioServerPlugInDriverRef driver, AudioObjectID device);
static OSStatus vmic_add_device_client(AudioServerPlugInDriverRef driver, AudioObjectID device, const AudioServerPlugInClientInfo *client_info);
static OSStatus vmic_remove_device_client(AudioServerPlugInDriverRef driver, AudioObjectID device, const AudioServerPlugInClientInfo *client_info);
static OSStatus vmic_perform_configuration_change(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action, void *info);
static OSStatus vmic_abort_configuration_change(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action, void *info);
static Boolean vmic_has_property(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address);
static OSStatus vmic_is_property_settable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address, Boolean *out_settable);
static OSStatus vmic_get_property_data_size(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 *out_size);
static OSStatus vmic_get_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 data_size, UInt32 *out_size, void *out_data);
static OSStatus vmic_set_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 data_size, const void *data);
static OSStatus vmic_start_io(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client_id);
static OSStatus vmic_stop_io(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client_id);
static OSStatus vmic_get_zero_timestamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client_id, Float64 *out_sample_time, UInt64 *out_host_time, UInt64 *out_seed);
static OSStatus vmic_will_do_io_operation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client_id, UInt32 operation, Boolean *out_will_do, Boolean *out_in_place);
static OSStatus vmic_begin_io_operation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client_id, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle);
static OSStatus vmic_do_io_operation(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream, UInt32 client_id, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *main_buffer, void *secondary_buffer);
static OSStatus vmic_end_io_operation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client_id, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle);

static AudioServerPlugInDriverInterface g_interface = {
  NULL,
  vmic_query_interface,
  vmic_add_ref,
  vmic_release,
  vmic_initialize,
  vmic_create_device,
  vmic_destroy_device,
  vmic_add_device_client,
  vmic_remove_device_client,
  vmic_perform_configuration_change,
  vmic_abort_configuration_change,
  vmic_has_property,
  vmic_is_property_settable,
  vmic_get_property_data_size,
  vmic_get_property_data,
  vmic_set_property_data,
  vmic_start_io,
  vmic_stop_io,
  vmic_get_zero_timestamp,
  vmic_will_do_io_operation,
  vmic_begin_io_operation,
  vmic_do_io_operation,
  vmic_end_io_operation,
};
static AudioServerPlugInDriverInterface *g_interface_ptr = &g_interface;
static AudioServerPlugInDriverRef const g_driver_ref = &g_interface_ptr;

static bool is_driver(const void *driver) {
  return driver == g_driver_ref;
}

__attribute__((visibility("default"))) void *SunshineVirtualMic_Create(CFAllocatorRef allocator, CFUUIDRef requested_type) {
  (void) allocator;
  if (requested_type == NULL || !CFEqual(requested_type, kAudioServerPlugInTypeUUID)) {
    return NULL;
  }
  return g_driver_ref;
}

static HRESULT vmic_query_interface(void *driver, REFIID uuid, LPVOID *out_interface) {
  if (!is_driver(driver) || out_interface == NULL) {
    return kAudioHardwareBadObjectError;
  }
  CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
  if (requested == NULL) {
    return kAudioHardwareIllegalOperationError;
  }
  HRESULT result = E_NOINTERFACE;
  if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
    vmic_add_ref(driver);
    *out_interface = g_driver_ref;
    result = S_OK;
  }
  CFRelease(requested);
  return result;
}

static ULONG vmic_add_ref(void *driver) {
  if (!is_driver(driver)) {
    return 0;
  }
  return atomic_fetch_add(&g_ref_count, 1) + 1;
}

static ULONG vmic_release(void *driver) {
  if (!is_driver(driver)) {
    return 0;
  }
  ULONG count = atomic_load(&g_ref_count);
  while (count > 0 && !atomic_compare_exchange_weak(&g_ref_count, &count, count - 1)) {}
  return count > 0 ? count - 1 : 0;
}

static OSStatus vmic_initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
  if (!is_driver(driver)) {
    return kAudioHardwareBadObjectError;
  }
  (void) host;
  mach_timebase_info_data_t timebase;
  if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.numer == 0) {
    return kAudioHardwareUnspecifiedError;
  }
  const Float64 host_ticks_per_second = 1e9 * timebase.denom / timebase.numer;
  g_host_ticks_per_period = host_ticks_per_second * VMIC_ZERO_TIMESTAMP_PERIOD / SUNSHINE_VMIC_SAMPLE_RATE;
  return kAudioHardwareNoError;
}

static OSStatus vmic_create_device(AudioServerPlugInDriverRef driver, CFDictionaryRef description, const AudioServerPlugInClientInfo *client_info, AudioObjectID *out_device) {
  (void) description;
  (void) client_info;
  (void) out_device;
  return is_driver(driver) ? kAudioHardwareUnsupportedOperationError : kAudioHardwareBadObjectError;
}

static OSStatus vmic_destroy_device(AudioServerPlugInDriverRef driver, AudioObjectID device) {
  (void) device;
  return is_driver(driver) ? kAudioHardwareUnsupportedOperationError : kAudioHardwareBadObjectError;
}

static OSStatus validate_device(AudioServerPlugInDriverRef driver, AudioObjectID device) {
  if (!is_driver(driver)) {
    return kAudioHardwareBadObjectError;
  }
  return device_for_object(device) != NULL ? kAudioHardwareNoError : kAudioHardwareBadDeviceError;
}

static OSStatus vmic_add_device_client(AudioServerPlugInDriverRef driver, AudioObjectID device, const AudioServerPlugInClientInfo *client_info) {
  (void) client_info;
  return validate_device(driver, device);
}

static OSStatus vmic_remove_device_client(AudioServerPlugInDriverRef driver, AudioObjectID device, const AudioServerPlugInClientInfo *client_info) {
  (void) client_info;
  return validate_device(driver, device);
}

static OSStatus vmic_perform_configuration_change(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action, void *info) {
  (void) action;
  (void) info;
  return validate_device(driver, device);
}

static OSStatus vmic_abort_configuration_change(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action, void *info) {
  (void) action;
  (void) info;
  return validate_device(driver, device);
}

static Boolean vmic_has_property(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address) {
  (void) client_pid;
  UInt32 size = 0;
  return is_driver(driver) && object_property(object, address, 0, NULL, 0, &size, NULL) == kAudioHardwareNoError;
}

static OSStatus vmic_is_property_settable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address, Boolean *out_settable) {
  (void) client_pid;
  if (!is_driver(driver)) {
    return kAudioHardwareBadObjectError;
  }
  if (out_settable == NULL) {
    return kAudioHardwareIllegalOperationError;
  }
  UInt32 size = 0;
  const OSStatus status = object_property(object, address, 0, NULL, 0, &size, NULL);
  if (status == kAudioHardwareNoError) {
    *out_settable = false;
  }
  return status;
}

static OSStatus vmic_get_property_data_size(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 *out_size) {
  (void) client_pid;
  if (!is_driver(driver)) {
    return kAudioHardwareBadObjectError;
  }
  return object_property(object, address, qualifier_size, qualifier, 0, out_size, NULL);
}

static OSStatus vmic_get_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 data_size, UInt32 *out_size, void *out_data) {
  (void) client_pid;
  if (!is_driver(driver)) {
    return kAudioHardwareBadObjectError;
  }
  if (out_data == NULL) {
    return kAudioHardwareIllegalOperationError;
  }
  return object_property(object, address, qualifier_size, qualifier, data_size, out_size, out_data);
}

static OSStatus vmic_set_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client_pid, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 data_size, const void *data) {
  (void) client_pid;
  (void) qualifier_size;
  (void) qualifier;
  (void) data_size;
  (void) data;
  if (!is_driver(driver)) {
    return kAudioHardwareBadObjectError;
  }
  UInt32 size = 0;
  const OSStatus status = object_property(object, address, 0, NULL, 0, &size, NULL);
  return status == kAudioHardwareNoError ? kAudioHardwareUnsupportedOperationError : status;
}

static OSStatus vmic_start_io(AudioServerPlugInDriverRef driver, AudioObjectID device_id, UInt32 client_id) {
  (void) client_id;
  const OSStatus status = validate_device(driver, device_id);
  if (status != kAudioHardwareNoError) {
    return status;
  }
  const vmic_device_t *device = device_for_object(device_id);

  pthread_mutex_lock(&g_state_mutex);
  UInt32 total_running = 0;
  for (size_t i = 0; i < VMIC_DEVICE_COUNT; ++i) {
    total_running += g_io_running[i];
  }
  // Both devices run on one timeline; it is only re-anchored once neither device is running.
  if (total_running == 0) {
    atomic_store_explicit(&g_clock_anchor, mach_absolute_time(), memory_order_release);
  }
  if (device == g_mic && g_io_running[device_index(device)] == 0) {
    ring_discard_pending();
  }
  ++g_io_running[device_index(device)];
  pthread_mutex_unlock(&g_state_mutex);
  return kAudioHardwareNoError;
}

static OSStatus vmic_stop_io(AudioServerPlugInDriverRef driver, AudioObjectID device_id, UInt32 client_id) {
  (void) client_id;
  const OSStatus status = validate_device(driver, device_id);
  if (status != kAudioHardwareNoError) {
    return status;
  }
  const vmic_device_t *device = device_for_object(device_id);

  pthread_mutex_lock(&g_state_mutex);
  OSStatus result = kAudioHardwareNoError;
  if (g_io_running[device_index(device)] == 0) {
    result = kAudioHardwareIllegalOperationError;
  } else {
    --g_io_running[device_index(device)];
  }
  pthread_mutex_unlock(&g_state_mutex);
  return result;
}

static OSStatus vmic_get_zero_timestamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client_id, Float64 *out_sample_time, UInt64 *out_host_time, UInt64 *out_seed) {
  (void) client_id;
  const OSStatus status = validate_device(driver, device);
  if (status != kAudioHardwareNoError) {
    return status;
  }
  // Derived purely from the shared anchor so both devices report identical timestamps without locking.
  const UInt64 anchor = atomic_load_explicit(&g_clock_anchor, memory_order_acquire);
  const UInt64 now = mach_absolute_time();
  const UInt64 periods = now > anchor ? (UInt64) ((Float64) (now - anchor) / g_host_ticks_per_period) : 0;
  *out_sample_time = (Float64) (periods * VMIC_ZERO_TIMESTAMP_PERIOD);
  *out_host_time = anchor + (UInt64) ((Float64) periods * g_host_ticks_per_period);
  *out_seed = 1;
  return kAudioHardwareNoError;
}

static bool device_performs(const vmic_device_t *device, UInt32 operation) {
  return device->is_input ? operation == kAudioServerPlugInIOOperationReadInput : operation == kAudioServerPlugInIOOperationWriteMix;
}

static OSStatus vmic_will_do_io_operation(AudioServerPlugInDriverRef driver, AudioObjectID device_id, UInt32 client_id, UInt32 operation, Boolean *out_will_do, Boolean *out_in_place) {
  (void) client_id;
  const OSStatus status = validate_device(driver, device_id);
  if (status != kAudioHardwareNoError) {
    return status;
  }
  if (out_will_do == NULL || out_in_place == NULL) {
    return kAudioHardwareIllegalOperationError;
  }
  *out_will_do = device_performs(device_for_object(device_id), operation);
  *out_in_place = true;
  return kAudioHardwareNoError;
}

static OSStatus vmic_begin_io_operation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client_id, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) {
  (void) client_id;
  (void) operation;
  (void) frames;
  (void) cycle;
  return validate_device(driver, device);
}

static OSStatus vmic_do_io_operation(AudioServerPlugInDriverRef driver, AudioObjectID device_id, AudioObjectID stream, UInt32 client_id, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *main_buffer, void *secondary_buffer) {
  (void) client_id;
  (void) cycle;
  (void) secondary_buffer;
  const OSStatus status = validate_device(driver, device_id);
  if (status != kAudioHardwareNoError) {
    return status;
  }
  const vmic_device_t *device = device_for_object(device_id);
  if (stream != device->stream) {
    return kAudioHardwareBadStreamError;
  }
  if (main_buffer == NULL || !device_performs(device, operation)) {
    return kAudioHardwareNoError;
  }
  if (device->is_input) {
    ring_read((Float32 *) main_buffer, frames);
  } else {
    ring_write((const Float32 *) main_buffer, frames);
  }
  return kAudioHardwareNoError;
}

static OSStatus vmic_end_io_operation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client_id, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) {
  (void) client_id;
  (void) operation;
  (void) frames;
  (void) cycle;
  return validate_device(driver, device);
}
