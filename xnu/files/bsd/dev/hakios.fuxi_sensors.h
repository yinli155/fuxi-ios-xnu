/*
 * hakios.fuxi_sensors.h -- SM8550 (Xiaomi 13 / fuxi) ADSP SSC (Qualcomm Sensing Hub) sensor driver.
 * Adapted from upstream HakiOS redwood_sensors.h (zero-FPU pure-integer QMI 400 + FastRPC + RO persist).
 *
 * Wire protocol verified against upstream:
 *   - libqmi data/qmi-service-ssc.json & qmi-enums-ssc.h (QRTR service 400 / SNS_CLIENT_SVC)
 *   - Codeberg DylanVanAssche/libssc (ssc-common.proto, ssc-sensor-suid.proto,
 *     ssc-sensor-{accelerometer,light,proximity,gyroscope,magnetometer}.proto,
 *     libssc-common-private.h, libssc-client.c, libssc-sensor.c)
 *   - Project-SunUEFI docs/devel/hardware/{sensors.md,ssc-vector.md} (SM8750 packed float 1025)
 *
 * Stages:
 *   - Stage 1 (default ON on adsp=1, 0 B cmdline, strictly read-only, zero boot delay):
 *       Enumerates "registry", "accel", "gyro", "ambient_light", "proximity", "mag" via
 *       QMI SNS_CLIENT_REQ (0x0020) SUID_LOOKUP (msg_id=512) + GET_ATTRIBUTES (msg_id=1)
 *       and reports all discovered SUIDs, metadata, sample counts and latest readings through
 *       sysctl kern.hakios.sensors_stats.
 *       Hardware inventory (NX789J / RedMagic 10 Pro SM8750): 5 physical SSC sensors
 *       (bmi26x accel+gyro, stk_stk3a7x als+prox, ak0991x mag); no discrete hardware
 *       barometer IC on board, and optional SSC software "pedometer" is intentionally left
 *       unsubscribed so dark-screen standby stays strictly 0-wakeup (RW_SENSOR_COUNT == 5).
 *   - Stage 2 (auto-enabled on adsp=1 with 0 B cmdline, auto-unsubscribes on panel-off
 *       and shutdown for zero idle power draw; configurable via RW sysctl kern.hakios.sensors_enable):
 *       bit 0 (0x01): Subscribe "accel" (10..25 Hz, kern.hakios.sensors_accel_hz) + gravity
 *                     4-way orientation hysteresis FSM (Portrait/UpsideDown/LandLeft/LandRight).
 *       bit 1 (0x02): Subscribe "ambient_light" (on-change or low-rate fallback) -> lux telemetry.
 *       bit 2 (0x04): Opt-in experimental kernel ALS -> MiniAppleARMBacklight coupling with
 *                     OLED under-display crosstalk deadband + full-wake-cycle manual yield
 *                     (default OFF because NX789J stk_stk3a7x sits under BOE NT37801 OLED
 *                     with +51..+223 lux white-page self-emission crosstalk).
 *       bit 3 (0x08): Also emit raw accel stream records to /dev/hakios-sensors
 *                     (orientation transitions & ALS updates are emitted whenever subscribed).
 *
 * Dual-compiled: KERNEL (XNU bsd/dev/) and host unit tests (!KERNEL).
 */
#ifndef _BSD_DEV_HAKIOS_FUXI_SENSORS_H_
#define _BSD_DEV_HAKIOS_FUXI_SENSORS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ssc_route.h"
#if defined(KERNEL) || defined(__APPLE__)
#include <sys/ioccom.h>
#else
#include <sys/ioctl.h>
#endif

/* ---- QRTR & QMI SSC service constants (libqmi data/qmi-service-ssc.json) ---- */

#define RW_SSC_QRTR_SERVICE             400u            /* 0x0190: SNS_CLIENT_SVC */
#define RW_SSC_QRTR_LOCAL_PORT          0x101u          /* dedicated local QRTR client port */

#define RW_SSC_QMI_HDR_LEN              7u
#define RW_SSC_QMI_TYPE_REQ             0x00u
#define RW_SSC_QMI_TYPE_RESP            0x02u
#define RW_SSC_QMI_TYPE_IND             0x04u

#define RW_SSC_QMI_MSG_CONTROL          0x0020u         /* SNS_CLIENT_REQ / SNS_CLIENT_RESP */
#define RW_SSC_QMI_MSG_REPORT_SMALL     0x0021u         /* SNS_CLIENT_REPORT_IND */
#define RW_SSC_QMI_MSG_REPORT_LARGE     0x0022u         /* SNS_CLIENT_JUMBO_REPORT_IND */

#define RW_SSC_QMI_REPORT_TYPE_SMALL    0x00u           /* QMI_SSC_REPORT_TYPE_SMALL */
#define RW_SSC_QMI_REPORT_TYPE_LARGE    0x01u           /* QMI_SSC_REPORT_TYPE_LARGE */

#define RW_SSC_TLV_REQ_DATA             0x01u           /* u16 len + protobuf bytes */
#define RW_SSC_TLV_REQ_REPORT_TYPE      0x10u           /* u8 QmiSscReportType */

#define RW_SSC_TLV_RESP_RESULT          0x02u           /* u16 result + u16 error */
#define RW_SSC_TLV_RESP_CLIENT_ID       0x10u           /* u64 client_id */
#define RW_SSC_TLV_RESP_SNS_RESULT      0x11u           /* u32 sns_std_error */

#define RW_SSC_TLV_IND_CLIENT_ID        0x01u           /* u64 client_id */
#define RW_SSC_TLV_IND_DATA             0x02u           /* u16 len + protobuf bytes */

/* ---- SSC Protobuf constants (libssc libssc-common-private.h & libssc-client-private.h) ---- */

#define RW_SSC_SUID_LOOKUP_LOW          0xABABABABABABABABULL
#define RW_SSC_SUID_LOOKUP_HIGH         0xABABABABABABABABULL

#define RW_SSC_PROC_APSS                1u              /* SNS_STD_CLIENT_PROCESSOR_APSS */
#define RW_SSC_SUSPEND_WAKEUP           0u              /* SNS_CLIENT_DELIVERY_WAKEUP */
#define RW_SSC_SUSPEND_NO_WAKEUP        1u              /* SNS_CLIENT_DELIVERY_NO_WAKEUP */

#define RW_SSC_MSG_ATTR_REQ             1u              /* SNS_STD_MSGID_SNS_STD_ATTR_REQ */
#define RW_SSC_MSG_DISABLE_REQ          10u             /* SNS_CLIENT_MSGID_SNS_CLIENT_DISABLE_REQ */
#define RW_SSC_MSG_ATTR_EVENT           128u            /* SNS_STD_MSGID_SNS_STD_ATTR_EVENT */
#define RW_SSC_MSG_FLUSH_EVENT          129u            /* SNS_STD_MSGID_SNS_STD_FLUSH_EVENT */
#define RW_SSC_MSG_ERROR_EVENT          130u            /* SNS_STD_MSGID_SNS_STD_ERROR_EVENT */
#define RW_SSC_MSG_RESAMPLER_CFG_EVENT  133u            /* SNS_STD_MSGID_SNS_STD_RESAMPLER_CONFIG_EVENT */
#define RW_SSC_MSG_SUID_REQ             512u            /* SNS_SUID_MSGID_SNS_SUID_REQ */
#define RW_SSC_MSG_ENABLE_CONT          513u            /* SNS_STD_SENSOR_MSGID_SNS_STD_SENSOR_CONFIG */
#define RW_SSC_MSG_ENABLE_ONCHANGE      514u            /* SNS_STD_SENSOR_MSGID_SNS_STD_ON_CHANGE_CONFIG */
#define RW_SSC_MSG_SUID_EVENT           768u            /* SNS_SUID_MSGID_SNS_SUID_EVENT (on SUID_LOOKUP) */
#define RW_SSC_MSG_PHYS_CONFIG_EVENT    768u            /* SNS_STD_SENSOR_MSGID_SNS_STD_SENSOR_PHYSICAL_CONFIG_EVENT */
#define RW_SSC_MSG_PROX_EVENT           769u            /* SNS_PROXIMITY_MSGID_SNS_PROXIMITY_EVENT */
#define RW_SSC_MSG_STD_EVENT            1025u           /* SNS_STD_SENSOR_MSGID_SNS_STD_SENSOR_EVENT */
#define RW_SSC_MSG_PROX_EVENT_REC       1031u           /* SNS_PROXIMITY_MSGID_SNS_PROXIMITY_EVENT_RECURRENT */

#define RW_SSC_RESAMPLER_RATE_FIXED     0u              /* SNS_RESAMPLER_RATE_FIXED */
#define RW_SSC_RESAMPLER_RATE_MINIMUM   1u              /* SNS_RESAMPLER_RATE_MINIMUM */

#define RW_SSC_ATTR_NAME                0u
#define RW_SSC_ATTR_VENDOR              1u
#define RW_SSC_ATTR_TYPE                2u
#define RW_SSC_ATTR_AVAILABLE           3u
#define RW_SSC_ATTR_SAMPLE_RATE         6u
#define RW_SSC_ATTR_STREAM_TYPE         16u
#define RW_SSC_ATTR_MOUNT_MATRIX        20u

#define RW_SSC_STREAM_CONTINUOUS        0u
#define RW_SSC_STREAM_ON_CHANGE         1u

/* Fixed stack/buffer limits (zero dynamic heap allocations) */
#define RW_SSC_MAX_REQ_PB               256u
#define RW_SSC_MAX_QMI_REQ              320u
#define RW_SSC_MAX_IND_EVENTS           64u
#define RW_SSC_MAX_SUIDS_PER_EVENT      8u
#define RW_SSC_MAX_STD_FLOATS           8u
#define RW_SSC_MAX_ATTR_RATES           8u
#define RW_SSC_MAX_PLACEMENT_FLOATS     12u

/* Stage 2 enable bitmask (sysctl kern.hakios.sensors_enable) */
#define RW_SENSOR_EN_ACCEL              (1u << 0)       /* subscribe "accel" + orientation FSM */
#define RW_SENSOR_EN_ALS                (1u << 1)       /* subscribe "ambient_light" lux telemetry */
#define RW_SENSOR_EN_AUTO_BL            (1u << 2)       /* couple ALS -> MiniAppleARMBacklight (requires EN_ALS) */
#define RW_SENSOR_EN_RAW_ACCEL_DEV      (1u << 3)       /* also push raw accel stream to /dev/hakios-sensors */
#define RW_SENSOR_EN_MAG                (1u << 4)       /* opt-in subscribe "mag" (ak0991x, default OFF) */
#define RW_SENSOR_EN_PROX               (1u << 5)       /* opt-in subscribe "proximity" (stk_stk3a7x, default OFF) */
#define RW_SENSOR_EN_MASK               0x3Fu
#define RW_SENSOR_EN_DEFAULT_STAGE2     (RW_SENSOR_EN_ACCEL | RW_SENSOR_EN_ALS)
#define RW_SENSOR_EN_AUTO_BL_OPTIN      (RW_SENSOR_EN_ACCEL | RW_SENSOR_EN_ALS | RW_SENSOR_EN_AUTO_BL)

#define RW_SENSOR_ACCEL_HZ_MIN          10u
#define RW_SENSOR_ACCEL_HZ_MAX          25u
#define RW_SENSOR_ACCEL_HZ_DEFAULT      20u
#define RW_SENSOR_ATTR_MAX_TRIES        3u
#define RW_SENSOR_ACCEL_IDLE_BATCH_US   250000u         /* 250 ms QSH batching when bright-idle (4 Hz AP wakeups) */
#define RW_SENSOR_ALS_IDLE_BATCH_US     1000000u        /* 1000 ms QSH batching for ON_CHANGE ALS (<=1 Hz AP wakeups) */
#define RW_SENSOR_RESAMPLER_MIN_GAP_MHZ 5000u           /* enable inline QSH resampler when min HW ODR > rate + 5 Hz */

/* ---- Sensor kinds ---- */

enum rw_sensor_kind {
	RW_SENSOR_ACCEL = 0,
	RW_SENSOR_GYRO  = 1,
	RW_SENSOR_ALS   = 2,
	RW_SENSOR_PROX  = 3,
	RW_SENSOR_MAG   = 4,
	RW_SENSOR_COUNT = 5,
};

/* ---- Device orientation enum (matches Apple UIDeviceOrientation 0..4) ---- */

enum rw_device_orientation {
	RW_ORIENT_UNKNOWN              = 0,
	RW_ORIENT_PORTRAIT             = 1,     /* UIDeviceOrientationPortrait (+Y up) */
	RW_ORIENT_PORTRAIT_UPSIDE_DOWN = 2,     /* UIDeviceOrientationPortraitUpsideDown (-Y up) */
	RW_ORIENT_LANDSCAPE_LEFT       = 3,     /* UIDeviceOrientationLandscapeLeft (+X up, top on left) */
	RW_ORIENT_LANDSCAPE_RIGHT      = 4,     /* UIDeviceOrientationLandscapeRight (-X up, top on right) */
};

/*
 * /dev/hakios-sensors: blocking character device ABI for iOS 26 userland HID bridge.
 *
 * Integration path into iOS 26 backboardd (libredwood26.dylib, matching inject.c):
 *   1. Create virtual HID services via IOHIDVirtualServiceClientCreateWithCallbacks():
 *      - Orientation / Accelerometer service:
 *          PrimaryUsagePage = 0xFF00 (kHIDPage_AppleVendor)
 *          PrimaryUsage     = 0x0003 (Accelerometer) / 0x0009 (DeviceOrientation)
 *          Built-In         = true
 *      - Optional ALS service (for future native CoreBrightness intake):
 *          PrimaryUsagePage = 0xFF00 (kHIDPage_AppleVendor)
 *          PrimaryUsage     = 0x0004 (ALS)
 *          Built-In         = true
 *   2. Read fixed-size struct redwood_sensor_event records from /dev/hakios-sensors:
 *      - REDWOOD_SENSOR_EVT_ORIENTATION:
 *          flags & 0xFF = enum rw_device_orientation (1..4 == UIDeviceOrientation)
 *          v0/v1/v2     = gravity (ax, ay, az) in mg
 *          Dispatch IOHIDEventCreateOrientationEvent(kCFAllocatorDefault, timestamp_abs,
 *              (double)orient, 0.0, 0.0, 0) (or set orientation integer field & dispatch via
 *              IOHIDVirtualServiceClientDispatchEvent).
 *      - REDWOOD_SENSOR_EVT_ACCEL (when RW_SENSOR_EN_RAW_ACCEL_DEV is set):
 *          v0/v1/v2     = accel (ax, ay, az) in mg (divide by 1000.0 for g)
 *          flags & 0xFF = accuracy (0..3)
 *          Dispatch IOHIDEventCreateAccelerometerEvent(kCFAllocatorDefault, timestamp_abs,
 *              v0 / 1000.0, v1 / 1000.0, v2 / 1000.0, 0).
 *      - REDWOOD_SENSOR_EVT_ALS:
 *          v0           = illuminance in milli-lux (divide by 1000.0 for lux)
 *          flags & 0xFF = accuracy (0..3)
 *          Dispatch IOHIDEventCreateAmbientLightSensorEvent(kCFAllocatorDefault, timestamp_abs,
 *              v0 / 1000.0, 0).
 */
#define HAKIOS_SENSORS_DEVICE           "/dev/hakios-sensors"
#define REDWOOD_SENSORS_DEVICE          HAKIOS_SENSORS_DEVICE

#define REDWOOD_SENSOR_EVT_ORIENTATION  1u
#define REDWOOD_SENSOR_EVT_ACCEL        2u
#define REDWOOD_SENSOR_EVT_ALS          3u
#define REDWOOD_SENSOR_EVT_PROX         4u
#define REDWOOD_SENSOR_EVT_MAG          5u              /* v0/v1/v2 = mx/my/mz in milli-uT, flags&0xFF = accuracy */
#define REDWOOD_SENSOR_FLAG_TEST        (1u << 16)      /* synthetic event from kern.hakios.sensors_orient_test */

struct redwood_sensor_event {
	uint64_t timestamp_abs;                 /* mach_absolute_time() when event was queued */
	uint32_t type;                          /* REDWOOD_SENSOR_EVT_* */
	uint32_t flags;                         /* ORIENTATION: enum 1..4; ACCEL/ALS: accuracy; PROX: near | (acc<<8) */
	int32_t  v0;                            /* accel/orient: ax_mg; ALS: lux_milli; PROX: distance */
	int32_t  v1;                            /* accel/orient: ay_mg */
	int32_t  v2;                            /* accel/orient: az_mg */
};

/*
 * On-demand high-rate SSC Gyroscope interface for Camera Action Mode EIS + Rolling-Shutter
 * skew compensation (completely disjoint from evt_ring and RW_SENSOR_EN_MASK so backboardd
 * is never flooded and idle power stays zero). Refcounted + 3s poll watchdog + panel-off release.
 */
#define RW_GYRO_RING_SIZE               128u    /* power of two (~615 ms @ 208 Hz, matches accel ring) */
#define RW_GYRO_BATCH_MAX               32u
#define RW_SENSOR_GYRO_HZ_MIN           50u
#define RW_SENSOR_GYRO_HZ_MAX           200u
#define RW_SENSOR_GYRO_HZ_DEFAULT       200u

struct rw_gyro_sample {
	uint64_t timestamp_abs;                 /* mach_absolute_time() on SSC sample arrival */
	int32_t  gx_mrad;                       /* angular velocity X in milli-rad/s */
	int32_t  gy_mrad;                       /* angular velocity Y in milli-rad/s */
	int32_t  gz_mrad;                       /* angular velocity Z in milli-rad/s */
	int32_t  accuracy;                      /* SSC accuracy 0..3 */
};

struct rw_gyro_ctl {
	uint32_t enable;                        /* in: 1=acquire ref, 0=release ref */
	uint32_t rate_hz;                       /* in: desired rate 50..200 Hz (0=default 200) */
	uint32_t active_refs;                   /* out: active client reference count */
	uint32_t applied_mhz;                   /* out: active SSC gyro rate in milli-Hz */
};

struct rw_gyro_batch {
	uint64_t since_seq;                     /* in: last seen seq (0=latest); out: newest seq */
	uint32_t count;                         /* out: valid samples copied (<= RW_GYRO_BATCH_MAX) */
	uint32_t dropped;                       /* out: ring overwrites / gap count */
	struct rw_gyro_sample samples[RW_GYRO_BATCH_MAX];
};

#define SNSIOC_GYRO_CTL                 _IOWR('S', 1, struct rw_gyro_ctl)
#define SNSIOC_G_GYRO_BATCH             _IOWR('S', 2, struct rw_gyro_batch)

/*
 * On-demand Magnetometer (ak0991x) & High-Rate Accelerometer (CoreMotion / Compass / ARKit VIO)
 * non-destructive sequence rings. Disjoint from legacy evt_ring so backboardd orientation reads
 * are never flooded and idle / panel-dark power draw stays strictly zero.
 */
#define RW_MAG_RING_SIZE                64u     /* power of two (~0.6..6.4 s @ 10..100 Hz) */
#define RW_MAG_BATCH_MAX                32u
#define RW_SENSOR_MAG_HZ_MIN            5u
#define RW_SENSOR_MAG_HZ_MAX            100u
#define RW_SENSOR_MAG_HZ_DEFAULT        50u

struct rw_mag_sample {
	uint64_t timestamp_abs;                 /* mach_absolute_time() on SSC sample arrival */
	int32_t  mx_mut;                        /* magnetic field X in milli-uT */
	int32_t  my_mut;                        /* magnetic field Y in milli-uT */
	int32_t  mz_mut;                        /* magnetic field Z in milli-uT */
	int32_t  accuracy;                      /* SSC accuracy 0..3 */
};

struct rw_mag_ctl {
	uint32_t enable;                        /* in: 0=release ref, 1=acquire ref, 2=update/keepalive */
	uint32_t rate_hz;                       /* in: desired rate 5..100 Hz (0=default 50) */
	uint32_t active_refs;                   /* out: active client reference count */
	uint32_t applied_mhz;                   /* out: active SSC mag rate in milli-Hz */
};

struct rw_mag_batch {
	uint64_t since_seq;                     /* in: last seen seq (0=latest); out: newest seq */
	uint32_t count;                         /* out: valid samples copied (<= RW_MAG_BATCH_MAX) */
	uint32_t dropped;                       /* out: ring overwrites / gap count */
	struct rw_mag_sample samples[RW_MAG_BATCH_MAX];
};

#define RW_ACCEL_RING_SIZE              128u    /* power of two (~640 ms @ 200 Hz) */
#define RW_ACCEL_BATCH_MAX              32u
#define RW_SENSOR_ACCEL_HIGH_HZ_MIN     20u
#define RW_SENSOR_ACCEL_HIGH_HZ_MAX     200u
#define RW_SENSOR_ACCEL_HIGH_HZ_DEFAULT 100u

struct rw_accel_sample {
	uint64_t timestamp_abs;                 /* mach_absolute_time() on SSC sample arrival */
	int32_t  ax_mg;                         /* acceleration X in milli-g (Android/QSH sign) */
	int32_t  ay_mg;                         /* acceleration Y in milli-g */
	int32_t  az_mg;                         /* acceleration Z in milli-g */
	int32_t  accuracy;                      /* SSC accuracy 0..3 */
};

struct rw_accel_ctl {
	uint32_t enable;                        /* in: 0=release ref, 1=acquire ref, 2=update/keepalive */
	uint32_t rate_hz;                       /* in: desired rate 20..200 Hz (0=default 100) */
	uint32_t active_refs;                   /* out: active client reference count */
	uint32_t applied_mhz;                   /* out: active SSC accel rate in milli-Hz */
};

struct rw_accel_batch {
	uint64_t since_seq;                     /* in: last seen seq (0=latest); out: newest seq */
	uint32_t count;                         /* out: valid samples copied (<= RW_ACCEL_BATCH_MAX) */
	uint32_t dropped;                       /* out: ring overwrites / gap count */
	struct rw_accel_sample samples[RW_ACCEL_BATCH_MAX];
};

#define SNSIOC_MAG_CTL                  _IOWR('S', 3, struct rw_mag_ctl)
#define SNSIOC_G_MAG_BATCH              _IOWR('S', 4, struct rw_mag_batch)
#define SNSIOC_ACCEL_CTL                _IOWR('S', 5, struct rw_accel_ctl)
#define SNSIOC_G_ACCEL_BATCH            _IOWR('S', 6, struct rw_accel_batch)

/*
 * On-demand Proximity (stk_stk3a7x, ON_CHANGE st=1) interface for call ear-blanking.
 * Strictly zero idle power when prox_client_refs == 0 (panel-off stays sub=0x0, 5000 ms standby).
 * Only when an active telephony/backboardd client holds prox_client_refs > 0 with wake_dark != 0
 * does ON_CHANGE proximity stay armed during panel-off so ear-away wakes the display.
 */
struct rw_prox_ctl {
	uint32_t enable;                        /* in: 0=release ref, 1=acquire ref, 2=keepalive */
	uint32_t wake_dark;                     /* in: 1=keep ON_CHANGE armed during dark=1 (active call) */
	uint32_t active_refs;                   /* out: active client reference count */
	uint32_t near_state;                    /* out: bit0=prox_valid, bit1=prox_near */
};

#define SNSIOC_PROX_CTL                 _IOWR('S', 7, struct rw_prox_ctl)

/* ---- Decoded QMI & Protobuf structures (fixed size, zero heap) ---- */

struct rw_ssc_suid {
	uint64_t low;
	uint64_t high;
};

struct rw_ssc_qmi_resp {
	uint16_t txn_id;
	uint16_t msg_id;
	uint16_t result;                        /* 0 = QMI_RESULT_SUCCESS */
	uint16_t error;
	bool     has_client_id;
	uint64_t client_id;
	bool     has_sns_result;
	uint32_t sns_result;
};

struct rw_ssc_qmi_ind {
	uint16_t       txn_id;
	uint16_t       msg_id;                  /* 0x0021 (small) or 0x0022 (large) */
	bool           has_client_id;
	uint64_t       client_id;
	const uint8_t *pb_data;                 /* points inside caller's packet buffer */
	uint16_t       pb_len;
};

struct rw_ssc_suid_event {
	char               data_type[32];
	uint32_t           suid_count;
	struct rw_ssc_suid suids[RW_SSC_MAX_SUIDS_PER_EVENT];
};

struct rw_ssc_attr_info {
	char     name[40];
	char     vendor[32];
	bool     has_available;
	bool     available;
	bool     has_stream_type;
	uint32_t stream_type;                   /* RW_SSC_STREAM_CONTINUOUS or ON_CHANGE */
	uint32_t rate_count;
	uint32_t rates_milli_hz[RW_SSC_MAX_ATTR_RATES];
	bool     has_mount_matrix;
	int32_t  mount_q16[9];                  /* 3x3 Q16.16 fixed-point (65536 = 1.0) */
	uint32_t placement_count;               /* raw attr_id=20 (SNS_STD_SENSOR_ATTRID_PLACEMENT) count */
	int32_t  placement_milli[RW_SSC_MAX_PLACEMENT_FLOATS]; /* diagnostic milli-units (never applied to accel) */
};

struct rw_ssc_std_event {
	uint32_t count;                         /* number of decoded floats (<= RW_SSC_MAX_STD_FLOATS) */
	uint32_t total_count;                   /* total floats seen on wire */
	uint32_t raw_f32[RW_SSC_MAX_STD_FLOATS];
	int64_t  val_milli[RW_SSC_MAX_STD_FLOATS];
	bool     val_valid[RW_SSC_MAX_STD_FLOATS];
	bool     has_accuracy;
	int32_t  accuracy;
};

struct rw_ssc_prox_event {
	int32_t near;                           /* 0 = FAR, 1 = NEAR */
	int32_t distance;
	int32_t accuracy;
	bool    has_near;
};

typedef void (*rw_ssc_event_cb_t)(void *ctx, struct rw_ssc_suid suid, uint32_t msg_id,
    uint64_t timestamp, const uint8_t *payload, size_t payload_len);

/* ---- Orientation Hysteresis FSM & ALS Filter state ---- */

#define RW_ORIENT_FLAT_NONE             0u
#define RW_ORIENT_FLAT_POS_Z            1u      /* flat posture with az_mg >= 0 */
#define RW_ORIENT_FLAT_NEG_Z            2u      /* flat posture with az_mg < 0 */

struct rw_orient_fsm {
	uint32_t current;                       /* enum rw_device_orientation */
	uint32_t pending;                       /* candidate orientation awaiting debounce */
	uint32_t pending_samples;
	uint64_t pending_since_ms;
	uint32_t transitions;
	uint32_t rejected_mag;
	uint32_t rejected_flat;
	uint8_t  flat_posture;                  /* RW_ORIENT_FLAT_* latest flat Z-sign state */
	uint8_t  flat_pad[3];
};

struct rw_als_filter {
	bool     initialized;
	uint32_t smooth_lux_milli;
	uint32_t last_applied_lux_milli;
	uint32_t last_applied_millinits;
	uint64_t last_apply_ms;
	uint32_t apply_count;
	bool     prev_initialized;
	uint32_t prev_applied_lux_milli;
	uint32_t prev_applied_millinits;
	uint64_t yield_backoff_until_ms;
	uint32_t yield_count;
	uint32_t last_crosstalk_mlux;           /* OLED white-page crosstalk upper bound for current DBV */
	uint32_t last_eff_hyst_mlux;            /* effective hysteresis deadband (mLux) */
	uint64_t dwell_since_ms;                /* monotonic timestamp when sustained excursion started */
	int8_t   dwell_dir;                     /* -1 = dimming, 0 = inside deadband, +1 = brightening */
	bool     manual_hold;                   /* yielded for rest of wake cycle after CoreBrightness/manual write */
	uint32_t last_raw_lux_milli;            /* latest raw ambient lux sample (for ON-CHANGE dwell poll) */
	uint32_t last_panel_dbv;                /* latest panel DBV paired with ALS sample */
	uint64_t last_sample_ms;                /* monotonic ms of latest raw sample or dwell poll step */
};

/*
 * SM8750 QTimer <-> mach_continuous_time() / mach_absolute_time() 1:1 clock synchronizer
 * (19.2 MHz, FP_ARITH=0, 0 ___udivti3).
 * Both CNTVCT_EL0 (dts/nx789j.dts timebase-frequency = 19200000) and ADSP SSC
 * sns_client_event.timestamp tick on the identical continuous 19.2 MHz SoC QTimer oscillator.
 * Locking offset_cont in the mach_continuous_time() domain keeps QTimer synchronized across
 * system sleep (mach_absolutetime_asleep jumps) with zero spurious resyncs while projecting
 * strictly monotonic timestamps back into the mach_absolute_time() domain for ARKit/CoreMotion.
 */
#define RW_QT_TICKS_PER_MS              19200ULL
#define RW_QT_STEP_RESYNC_TICKS         9600000ULL      /* 500 ms: step resync (ADSP SSR) */
#define RW_QT_MAX_LAG_TICKS             6144000ULL      /* 320 ms: 250 ms idle batch + 70 ms GLINK headroom */
#define RW_QT_DRIFT_CAP_TICKS           2ULL            /* ~0.1 us/sample: shared 19.2 MHz XO ultra-low-jitter floor */

struct rw_qtimer_sync {
	bool     initialized;
	uint64_t offset_abs;                    /* latest projected (now_abs - qtimer_ts) */
	uint64_t offset_cont;                   /* continuous-domain (mach_continuous_time - qtimer_ts) */
	uint64_t last_sleep_delta;              /* last observed (mach_continuous_time - mach_absolute_time) */
	uint32_t mapped_count;                  /* samples mapped via hardware QTimer timestamp */
	uint32_t resync_count;                  /* step resyncs (> 500 ms hardware jump / ADSP SSR) */
	uint32_t clamp_count;                   /* strict monotonicity or lag bound clamps */
	uint32_t fallback_count;                /* qtimer_ts == 0 fallbacks to now_abs */
	uint32_t sleep_bridge_count;            /* sleep transitions bridged cleanly with 0 resyncs */
};

/*
 * Pure-integer online Magnetometer (ak0991x) hard-iron & diagonal soft-iron calibrator
 * with transient magnetic spike immunity & slow self-healing envelope recovery (FP_ARITH=0).
 * Tolerates NX789J's ~169 uT chassis Z hard-iron offset while rejecting transient >350 uT
 * saturation spikes and 1..3 sample magnetic interference jumps (>80 uT) without poisoning
 * calibration state.
 */
#define RW_MAG_CAL_MAX_UT               350             /* max valid raw |B| envelope in uT (NX789J Z-offset safe) */
#define RW_MAG_CAL_MAX_MUT              350000          /* 350 uT in milli-uT */
#define RW_MAG_CAL_MIN_NORM_UT2         25LL            /* < 5 uT stuck-zero floor */
#define RW_MAG_CAL_JUMP_AXIS_MUT        80000           /* 80 uT single-axis transient spike gate */
#define RW_MAG_CAL_JUMP_L1_MUT          135000          /* 135 uT L1 transient spike gate (450 deg/s @ 10 Hz safe) */
#define RW_MAG_CAL_JUMP_CLUSTER_MUT     35000           /* 35 uT cluster radius for genuine env shift */
#define RW_MAG_CAL_JUMP_CONFIRM         4u              /* 4 consecutive shifted samples -> env reset */
#define RW_MAG_CAL_MIN_SAMPLES          24u             /* min accepted samples before applying cal */
#define RW_MAG_CAL_MIN_SPAN_MUT         20000           /* 20 uT min axis excursion span */
#define RW_MAG_CAL_MAX_SPAN_MUT         220000          /* 220 uT max axis span for soft-iron scaling */
#define RW_MAG_CAL_MAX_AXIS_RATIO_PCT   185LL           /* max span_hi/span_lo (1.85x): allows 1.69x ellipsoid, blocks 2.0x 180-deg half-arc */
#define RW_MAG_CAL_SHELL_LO_PCT         45LL            /* 0.45x radius lower shell bound for rapid 90/180-deg spin */
#define RW_MAG_CAL_SHELL_HI_PCT         165LL           /* 1.65x radius upper shell bound for rapid 90/180-deg spin */
#define RW_MAG_CAL_SHELL_HI_FLOOR_UT    85LL            /* minimum 85 uT shell ceiling around calibrated center */
#define RW_MAG_CAL_BLEND_ONE            256u            /* Q8 1.0 full calibrated blend */
#define RW_MAG_CAL_BLEND_STEP           64u             /* 4-sample smooth blend on initial lock (anti-needle-whip) */
#define RW_MAG_CAL_Z_STATIC_BIAS_MUT    65000           /* >65 uT static unrotated axis bias (NX789J +169 uT Z) */
#define RW_MAG_CAL_DECAY_STRIDE         128u            /* samples between gentle inward envelope relax */
#define RW_MAG_CAL_SCALE_ONE            4096            /* Q12 1.000 */
#define RW_MAG_CAL_SCALE_MIN            2662            /* Q12 0.650 lower safety clamp */
#define RW_MAG_CAL_SCALE_MAX            6349            /* Q12 1.550 upper safety clamp */

struct rw_mag_cal {
	bool     initialized;
	bool     has_clean;
	uint8_t  level;                         /* 0=uncal, 1=1-axis, 2=2D hard+soft, 3=3D hard+soft */
	uint8_t  jump_streak;                   /* consecutive shifted-environment samples */
	uint8_t  quad_mask[3];                  /* 4-quadrant coverage bits for XY/XZ/YZ planes (anti-90-deg false lock) */
	uint16_t blend_q8;                      /* smooth 0..256 initial-lock blend (anti-step needle whip) */
	uint32_t accepted_samples;
	uint32_t spike_rejects;                 /* transient spikes rejected without poisoning */
	uint32_t env_resets;                    /* confirmed magnetic environment shift resets */
	int32_t  radius_mut;                    /* calibrated geomagnetic radius estimate (milli-uT) */
	int32_t  ema_mut[3];                    /* fast baseline tracker for spike innovation gate */
	int32_t  jump_anchor_mut[3];            /* candidate new-environment anchor */
	int32_t  min_mut[3];                    /* tracked lower envelope (milli-uT) */
	int32_t  max_mut[3];                    /* tracked upper envelope (milli-uT) */
	int32_t  bias_mut[3];                   /* smoothed hard-iron offset (milli-uT) */
	int32_t  scale_q12[3];                  /* smoothed diagonal soft-iron gain (Q12, 4096=1.0) */
	int32_t  last_clean_mut[3];             /* last clean calibrated output (for spike hold) */
};

/* Wave-16 ALS cold-boot settle & CoreBrightness handoff guards (0 first-jump) */
#define RW_ALS_COLD_SETTLE_MS           3000ULL         /* silent EMA warm-up after boot or dark->bright wake */
#define RW_ALS_CB_HANDOFF_GRACE_MS      12000ULL        /* wait for CoreBrightness initial brightness commit (mseq 0->1+) */
#define RW_ALS_DEV_PUSH_MIN_MS          1000ULL         /* min ms between routine /dev/hakios-sensors ALS wakeups */
#define RW_ALS_DEV_PUSH_KEEPALIVE_MS    10000ULL        /* max ms before pushing a minor changed ALS reading */
#define RW_ALS_DEV_PUSH_DELTA_MLUX      5000u           /* >= 5 lux or >= 10% change wakes /dev/hakios-sensors */

/* ---- Pure-C protocol, math & state-machine API (tested on host & linked in kernel) ---- */

bool     rw_f32_bits_to_milli(uint32_t bits, int64_t *out_milli);
uint32_t rw_milli_to_f32_bits(uint32_t milli_pos);

int  rw_ssc_qmi_encode_req(uint16_t txn_id, const uint8_t *pb, uint16_t pb_len,
         uint8_t report_type, uint8_t *out, size_t cap);
bool rw_ssc_qmi_decode_resp(const uint8_t *pkt, size_t len, struct rw_ssc_qmi_resp *out);
bool rw_ssc_qmi_decode_ind(const uint8_t *pkt, size_t len, struct rw_ssc_qmi_ind *out);

int  rw_ssc_pb_encode_suid_req(const char *data_type, bool register_updates, bool default_only,
         uint8_t *out, size_t cap);
int  rw_ssc_pb_encode_attr_req(struct rw_ssc_suid suid, uint8_t *out, size_t cap);
int  rw_ssc_pb_encode_enable_continuous(struct rw_ssc_suid suid, uint32_t rate_milli_hz,
         uint8_t *out, size_t cap);
int  rw_ssc_pb_encode_enable_continuous_ex(struct rw_ssc_suid suid, uint32_t rate_milli_hz,
         uint32_t batch_period_us, uint32_t flush_period_us, bool enable_resampler,
         uint32_t resampler_rate_type, bool resampler_filter, uint8_t *out, size_t cap);
int  rw_ssc_pb_encode_enable_onchange(struct rw_ssc_suid suid, uint8_t *out, size_t cap);
int  rw_ssc_pb_encode_enable_onchange_ex(struct rw_ssc_suid suid, uint32_t batch_period_us,
         uint32_t flush_period_us, uint8_t *out, size_t cap);
int  rw_ssc_pb_encode_disable(struct rw_ssc_suid suid, uint8_t *out, size_t cap);

int  rw_ssc_pb_decode_event_msg(const uint8_t *pb, size_t pb_len, rw_ssc_event_cb_t cb, void *ctx);
bool rw_ssc_pb_decode_suid_event(const uint8_t *payload, size_t len, struct rw_ssc_suid_event *out);
bool rw_ssc_pb_decode_attr_event(const uint8_t *payload, size_t len, struct rw_ssc_attr_info *out);
bool rw_ssc_pb_decode_std_sensor_event(const uint8_t *payload, size_t len, struct rw_ssc_std_event *out);
bool rw_ssc_pb_decode_prox_event(const uint8_t *payload, size_t len, struct rw_ssc_prox_event *out);
bool rw_ssc_pb_decode_resampler_cfg_event(const uint8_t *payload, size_t len, uint32_t *rate_mhz_out);

void rw_ssc_mount_matrix_identity(int32_t mat_q16[9]);
bool rw_ssc_mount_matrix_is_valid(const int32_t mat_q16[9]);
void rw_ssc_apply_mount_matrix_mg(const int32_t mat_q16[9],
         int32_t x_mps2_milli, int32_t y_mps2_milli, int32_t z_mps2_milli,
         int32_t *ox_mg, int32_t *oy_mg, int32_t *oz_mg);
void rw_ssc_apply_mount_matrix_mrad(const int32_t mat_q16[9],
         int32_t rx_mrad, int32_t ry_mrad, int32_t rz_mrad,
         int32_t *ox_mrad, int32_t *oy_mrad, int32_t *oz_mrad);
uint32_t rw_ssc_pick_accel_rate_milli_hz(const struct rw_ssc_attr_info *attr, uint32_t target_hz);
uint32_t rw_ssc_pick_accel_high_rate_milli_hz(const struct rw_ssc_attr_info *attr, uint32_t target_hz);
uint32_t rw_ssc_pick_gyro_rate_milli_hz(const struct rw_ssc_attr_info *attr, uint32_t target_hz);
uint32_t rw_ssc_pick_mag_rate_milli_hz(const struct rw_ssc_attr_info *attr, uint32_t target_hz);
uint32_t rw_ssc_pick_low_power_rate_milli_hz(const struct rw_ssc_attr_info *attr, uint32_t max_mhz,
             uint32_t fallback_mhz);
bool     rw_ssc_accel_needs_resampler(const struct rw_ssc_attr_info *attr, uint32_t rate_mhz);
uint32_t rw_sensors_pick_batch_period_us(enum rw_sensor_kind kind, uint32_t target_hz,
             uint32_t enable_mask, uint32_t client_refs);
bool     rw_sensors_reconfig_needs_disable(bool was_sub, bool prev_rsmp, bool new_rsmp,
             uint32_t prev_batch_us, uint32_t new_batch_us);
uint32_t rw_sensors_worker_sleep_ms_w16(bool panel_dark, uint32_t active_sub_mask, uint32_t enable_mask,
             uint32_t any_client_refs, bool gyro_subscribed, bool als_ramp_active,
             bool als_dwell_active, bool need_attr_or_reprobe, bool coalesce);
bool     rw_sensors_als_should_push_dev(bool prev_valid, uint32_t prev_lux_milli, uint64_t prev_ms,
             uint32_t new_lux_milli, uint64_t now_ms);
uint32_t rw_sensors_effective_accel_hz(uint32_t base_hz, uint32_t accel_client_refs, uint32_t accel_target_hz);
uint32_t rw_sensors_effective_mag_hz(bool sysctl_mag_on, uint32_t mag_client_refs, uint32_t mag_target_hz);
uint32_t rw_sensors_default_enable_mask(uint32_t boot_mode, unsigned discovered_count,
             bool user_override, uint32_t cur_mask);
bool     rw_sensors_ctl_apply_dark_aware(uint32_t enable, uint32_t rate_hz, uint32_t hz_min,
             uint32_t hz_max, uint32_t hz_def, bool panel_dark, uint32_t *refs,
             uint32_t *target_hz, uint64_t *last_poll_ms, uint64_t now_ms);
bool     rw_sensors_want_prox(bool panel_dark, bool svc_ok, bool sysctl_prox_on,
             uint32_t prox_client_refs, bool prox_wake_dark);
bool     rw_sensors_prox_ctl_apply(uint32_t enable, uint32_t wake_dark, bool panel_dark,
             uint32_t *refs, bool *prox_wake_dark, uint64_t *last_poll_ms, uint64_t now_ms);
bool     rw_sensors_prox_should_emit(bool prev_valid, int32_t prev_near, int32_t new_near);

void     rw_qtimer_sync_init(struct rw_qtimer_sync *sync);
void     rw_qtimer_sync_reset_offset(struct rw_qtimer_sync *sync);
void     rw_qtimer_sync_prime_cont(struct rw_qtimer_sync *sync, uint64_t newest_qtimer_ts,
             uint64_t now_cont, uint64_t now_abs);
uint64_t rw_qtimer_sync_map_cont(struct rw_qtimer_sync *sync, uint64_t qtimer_ts,
             uint64_t now_cont, uint64_t now_abs, uint64_t *stream_last_ts);
uint64_t rw_qtimer_sync_map(struct rw_qtimer_sync *sync, uint64_t qtimer_ts, uint64_t now_abs,
             uint64_t *stream_last_ts);
void     rw_mag_cal_init(struct rw_mag_cal *cal);
void     rw_mag_cal_reset(struct rw_mag_cal *cal);
bool     rw_mag_cal_update(struct rw_mag_cal *cal, int32_t raw_x, int32_t raw_y, int32_t raw_z,
             int32_t *out_x, int32_t *out_y, int32_t *out_z, int32_t *out_acc);
uint32_t rw_sensors_batch_window(uint64_t since, uint64_t head, uint32_t ring_sz,
             uint32_t batch_max, uint32_t *dropped_total, uint64_t *start_out,
             uint64_t *next_since_out);
uint32_t rw_sensors_batch_window_fresh(uint64_t since, uint64_t head, uint64_t fresh_seq,
             uint32_t ring_sz, uint32_t batch_max, uint32_t *dropped_total,
             uint64_t *start_out, uint64_t *next_since_out);
uint32_t rw_sensors_missing_attr_mask(const bool discovered[RW_SENSOR_COUNT],
             const bool attr_done[RW_SENSOR_COUNT], const uint8_t attr_tries[RW_SENSOR_COUNT],
             uint8_t max_tries);

void rw_orient_fsm_init(struct rw_orient_fsm *fsm);
bool rw_orient_fsm_update(struct rw_orient_fsm *fsm, int32_t ax_mg, int32_t ay_mg, int32_t az_mg,
         uint64_t now_ms, uint32_t *new_orient_out);
const char *rw_orient_name(uint32_t orient);

void     rw_als_filter_init(struct rw_als_filter *f);
bool     rw_als_cold_boot_ready(uint32_t panel_dbv, uint32_t manual_seq, bool manual_seq_valid,
             uint64_t now_ms, uint64_t bright_since_ms, uint64_t boot_since_ms);
void     rw_als_filter_seed_baseline(struct rw_als_filter *f, uint32_t lux_milli, uint32_t panel_dbv,
             uint64_t now_ms);
uint32_t rw_sensors_lux_to_millinits(uint32_t lux_milli);
uint32_t rw_als_dbv_to_millinits(uint32_t panel_dbv);
uint32_t rw_als_ramp_step_millinits(uint32_t cur_mn, uint32_t target_mn);
uint32_t rw_als_white_crosstalk_mlux(uint32_t panel_dbv);
bool     rw_als_filter_update(struct rw_als_filter *f, uint32_t lux_milli, uint64_t now_ms,
             uint32_t *millinits_out);
bool     rw_als_filter_update_ex(struct rw_als_filter *f, uint32_t lux_milli, uint32_t panel_dbv,
             uint64_t now_ms, uint32_t *millinits_out);
bool     rw_als_filter_poll_dwell(struct rw_als_filter *f, uint32_t panel_dbv, uint64_t now_ms,
             uint32_t *millinits_out);
void     rw_als_filter_on_yield(struct rw_als_filter *f, uint64_t now_ms);
void     rw_als_filter_on_manual_hold(struct rw_als_filter *f);

/* ========================================================================== *
 * Stage 2 FastRPC sensorspd Reverse-RPC + Read-Only ext4 Persist Registry    *
 * Wire-verified against Linux drivers/misc/fastrpc.c & qualcomm/fastrpc 1.0.7*
 * ========================================================================== */

/* ---- FastRPC transport constants (Linux drivers/misc/fastrpc.c) ---- */
#define RW_FRPC_SENSORS_PD              2u
#define RW_FRPC_INIT_HANDLE             1u
#define RW_FRPC_RMID_INIT_ATTACH        0u
#define RW_FRPC_RMID_INIT_RELEASE       1u

#define RW_FRPC_LISTENER_HANDLE         3u      /* _const_adsp_listener_handle (non-domain) */
#define RW_FRPC_LISTENER1_HANDLE        7u      /* _const_adsp_listener1_handle (domain) */
#define RW_FRPC_REMOTECTL_HANDLE        0u      /* _const_remotectl_handle (non-domain) */
#define RW_FRPC_REMOTECTL1_HANDLE       8u      /* _const_remotectl1_handle (domain) */

#define RW_FRPC_PD_NOTIFY_CTX           0xABCDABCDULL
#define RW_FRPC_ALIGN                   128u
#define RW_FRPC_PAGE_SIZE               4096u   /* Linux/DSP FastRPC 4 KiB page granule */
#define RW_FRPC_MAX_FDLIST              16u
#define RW_FRPC_MAX_CRCLIST             64u
#define RW_FRPC_MAX_ARGS                16u

/* Reverse-RPC local handles served to ADSP sensorspd */
#define RW_FRPC_H_REMOTECTL             0u
#define RW_FRPC_H_APPS_STD              0x10u
#define RW_FRPC_H_APPS_MEM              0x11u
#define RW_FRPC_H_ADSPMSGD              0x12u

/* FastRPC scalars helpers (matching Linux & qualcomm/fastrpc remote.h) */
#define RW_FRPC_SCALARS_EX(attr, mid, inb, outb, inh, outh) \
	((((uint32_t)(attr) & 0x07u) << 29) | \
	 (((uint32_t)(mid)  & 0x1Fu) << 24) | \
	 (((uint32_t)(inb)  & 0xFFu) << 16) | \
	 (((uint32_t)(outb) & 0xFFu) <<  8) | \
	 (((uint32_t)(inh)  & 0x0Fu) <<  4) | \
	  ((uint32_t)(outh) & 0x0Fu))
#define RW_FRPC_SCALARS(mid, inb, outb) RW_FRPC_SCALARS_EX(0u, (mid), (inb), (outb), 0u, 0u)

#define RW_FRPC_SC_METHOD(sc)           (((sc) >> 24) & 0x1Fu)
#define RW_FRPC_SC_INBUFS(sc)           (((sc) >> 16) & 0xFFu)
#define RW_FRPC_SC_OUTBUFS(sc)          (((sc) >>  8) & 0xFFu)
#define RW_FRPC_SC_INHANDLES(sc)        (((sc) >>  4) & 0x0Fu)
#define RW_FRPC_SC_OUTHANDLES(sc)       ((sc) & 0x0Fu)
#define RW_FRPC_SC_NBUFS(sc)            (RW_FRPC_SC_INBUFS(sc) + RW_FRPC_SC_OUTBUFS(sc))

/* HLOS AEE error codes (qualcomm/fastrpc inc/AEEStdErr.h, AEE_EOFFSET == 0 on HLOS) */
#define RW_AEE_SUCCESS                  0
#define RW_AEE_EFAILED                  0x001
#define RW_AEE_ENOMEMORY                0x002
#define RW_AEE_EBADSTATE                0x00D
#define RW_AEE_EBADPARM                 0x00E
#define RW_AEE_EUNSUPPORTED             0x014
#define RW_AEE_EBUFFERTOOSMALL          0x026
#define RW_AEE_ENOSUCHMOD               0x03E
#define RW_AEE_EFILE                    0x201

/* DSP-originating AEE error codes (DSP_AEE_EOFFSET == 0x80000400) */
#define RW_DSP_AEE_EOFFSET              0x80000400u
#define RW_DSP_AEE_EBADSTATE            (RW_DSP_AEE_EOFFSET + 0x00Du)
#define RW_DSP_AEE_EUNSUPPORTED         (RW_DSP_AEE_EOFFSET + 0x014u)
#define RW_DSP_AEE_ENOSUCHMOD           (RW_DSP_AEE_EOFFSET + 0x03Eu)
#define RW_DSP_AEE_ERPC                 (RW_DSP_AEE_EOFFSET + 0x200u)

/* Linux ARM64 ABI errnos expected by ADSP apps_std client */
#define RW_LIN_ENOENT                   2
#define RW_LIN_EBADF                    9
#define RW_LIN_ENOMEM                   12
#define RW_LIN_EACCES                   13
#define RW_LIN_EEXIST                   17
#define RW_LIN_ENOTDIR                  20
#define RW_LIN_EISDIR                   21
#define RW_LIN_EINVAL                   22
#define RW_LIN_EMFILE                   24
#define RW_LIN_ENOSPC                   28
#define RW_LIN_ESTALE                   116

/* FastRPC GLINK wire structures (exact layout from Linux drivers/misc/fastrpc.c) */
struct rw_frpc_msg {
	int32_t  client_id;
	int32_t  tid;
	uint64_t ctx;
	uint32_t handle;
	uint32_t sc;
	uint64_t addr;
	uint64_t size;
};

struct rw_frpc_rsp {
	uint64_t ctx;
	int32_t  retval;
	uint32_t pad;
};

struct rw_frpc_remote_buf {
	uint64_t pv;
	uint64_t len;
};

struct rw_frpc_invoke_buf {
	uint32_t num;
	uint32_t pgidx;
};

struct rw_frpc_phy_page {
	uint64_t addr;
	uint64_t size;
};

struct rw_frpc_arg {
	void    *ptr;
	uint64_t len;
};

/* apps_std_STAT (96 B exact wire layout from qualcomm/fastrpc apps_std.h) */
struct rw_apps_std_stat {
	uint64_t tsz;
	uint64_t dev;
	uint64_t ino;
	uint32_t mode;
	uint32_t nlink;
	uint64_t rdev;
	uint64_t size;
	int64_t  atime;
	int64_t  atimensec;
	int64_t  mtime;
	int64_t  mtimensec;
	int64_t  ctime;
	int64_t  ctimensec;
};

/* ---- Read-only ext4 filesystem reader (zero heap, zero writes) ---- */

typedef int (*rw_block_read_fn)(void *ctx, uint64_t off, void *buf, uint64_t len);

#define RW_EXT4_BLK_CACHE_SLOTS         16u
#define RW_EXT4_INO_CACHE_SLOTS         16u

struct rw_ext4_blk_slot {
	bool     valid;
	uint64_t pblock;
	uint8_t  data[4096];
};

struct rw_ext4_ino_slot {
	bool     valid;
	uint32_t ino;
	uint8_t  raw[128];
};

struct rw_ext4_fs {
	bool                    mounted;
	rw_block_read_fn        read_fn;
	void                   *read_ctx;
	uint32_t                block_size;
	uint32_t                blocks_per_group;
	uint32_t                inodes_per_group;
	uint32_t                inode_size;
	uint32_t                desc_size;
	uint32_t                first_data_block;
	uint32_t                groups_count;
	uint32_t                inodes_count;
	uint64_t                blocks_count;
	uint32_t                feature_incompat;
	uint32_t                io_reads;       /* underlying block read_fn calls */
	bool                    cache_grp_valid;
	uint32_t                cache_grp;
	uint8_t                 cache_desc[64];
	uint32_t                cache_ino_next;
	struct rw_ext4_ino_slot cache_ino[RW_EXT4_INO_CACHE_SLOTS];
	uint32_t                cache_blk_next;
	struct rw_ext4_blk_slot cache_blk[RW_EXT4_BLK_CACHE_SLOTS];
	uint8_t                 blk_buf[4096];
	uint8_t                 ind_buf[4096];
	uint8_t                 dind_buf[4096];
	uint8_t                 ext_buf[4096];
};

struct rw_ext4_stat {
	uint32_t ino;
	uint16_t mode;
	uint16_t nlink;
	uint64_t size;
	int64_t  atime;
	int64_t  mtime;
	int64_t  ctime;
	bool     is_dir;
	bool     is_reg;
};

struct rw_ext4_dir_cursor {
	uint32_t dir_ino;
	uint64_t dir_size;
	uint64_t byte_off;
};

struct rw_ext4_dirent {
	uint32_t ino;
	uint8_t  file_type;
	char     name[256];
};

bool rw_ext4_mount(struct rw_ext4_fs *fs, rw_block_read_fn read_fn, void *read_ctx);
bool rw_ext4_lookup(struct rw_ext4_fs *fs, const char *path, struct rw_ext4_stat *st_out);
int  rw_ext4_read_file(struct rw_ext4_fs *fs, uint32_t ino, uint64_t offset, uint8_t *dst,
         size_t len, size_t *read_out);
bool rw_ext4_opendir(struct rw_ext4_fs *fs, const char *path, struct rw_ext4_dir_cursor *cur);
int  rw_ext4_readdir(struct rw_ext4_fs *fs, struct rw_ext4_dir_cursor *cur,
         struct rw_ext4_dirent *ent_out, bool *eof_out);

/* ---- Virtual Sensor Registry VFS (persist ext4 RO + virtual config + RAM overlay) ---- */

#define RW_REGFS_MAX_JSON               128u
#define RW_REGFS_JSON_LST_CAP           8192u
#define RW_REGFS_MAX_OVERLAY            48u             /* > RW_REGFS_MAX_FDS (32) so LRU eviction always finds a closed slot */
#define RW_REGFS_OVERLAY_CAP            24576u
#define RW_REGFS_MAX_FDS                32u
#define RW_REGFS_MAX_DIRS               8u
#define RW_REGFS_FD_BASE                100

struct rw_regfs_json_entry {
	char     name[64];
	int64_t  mtime;
	uint64_t size;
};

struct rw_regfs_overlay {
	bool     used;
	bool     deleted;
	char     path[160];
	uint32_t len;
	int64_t  mtime;
	uint64_t access_seq;
	uint8_t  data[RW_REGFS_OVERLAY_CAP];
};

enum rw_regfs_fd_kind {
	RW_REGFS_FD_NONE = 0,
	RW_REGFS_FD_EXT4,
	RW_REGFS_FD_VIRT_CFG,
	RW_REGFS_FD_VIRT_JSON_LST,
	RW_REGFS_FD_VIRT_EMPTY_JSON,
	RW_REGFS_FD_OVERLAY,
};

struct rw_regfs_fd {
	enum rw_regfs_fd_kind kind;
	bool                  writable;
	uint32_t              ext4_ino;
	uint32_t              overlay_idx;
	uint64_t              size;
	uint64_t              pos;
	bool                  eof_flag;
};

enum rw_regfs_dir_kind {
	RW_REGFS_DIR_NONE = 0,
	RW_REGFS_DIR_EXT4,
	RW_REGFS_DIR_VIRT_SENSORS,
	RW_REGFS_DIR_VIRT_CONFIG,
};

struct rw_regfs_dir {
	enum rw_regfs_dir_kind    kind;
	uint64_t                  handle;
	uint32_t                  virt_idx;
	struct rw_ext4_dir_cursor ext4_cur;
};

struct rw_regfs {
	struct rw_ext4_fs         *ext4;
	bool                       persist_ok;
	uint32_t                   json_count;
	struct rw_regfs_json_entry json_entries[RW_REGFS_MAX_JSON];
	char                       json_lst[RW_REGFS_JSON_LST_CAP];
	uint32_t                   json_lst_len;
	char                       reg_version[32];
	bool                       reg_version_from_persist;
	char                       virt_reg_config[160];
	uint32_t                   virt_reg_config_len;
	struct rw_regfs_overlay    overlays[RW_REGFS_MAX_OVERLAY];
	struct rw_regfs_fd         fds[RW_REGFS_MAX_FDS];
	struct rw_regfs_dir        dirs[RW_REGFS_MAX_DIRS];
	uint64_t                   next_dir_handle;
	uint64_t                   overlay_seq;

	/* Diagnostic counters for kern.hakios.sensors_stats */
	uint32_t                   open_ok;
	uint32_t                   open_err;
	uint32_t                   so_miss;     /* expected optional DSP .so misses (e.g. sns_tppe.so) */
	uint32_t                   stat_ok;
	uint32_t                   stat_err;
	uint32_t                   read_ops;
	uint32_t                   write_ops;
	uint32_t                   dir_ops;
	uint32_t                   persist_reg_files;
	uint32_t                   overlay_evicts;
	uint32_t                   overlay_reclaims;
	char                       last_path[96];
	char                       last_miss[96];
};

struct rw_frpc_rev_stats {
	uint32_t rev_total;
	uint32_t remotectl_calls;
	uint32_t apps_std_calls;
	uint32_t apps_mem_calls;
	uint32_t adspmsgd_calls;
	uint32_t unknown_calls;
	uint32_t rev_err_cnt;
	uint32_t fd_fallback_cnt;       /* expected apps_std fopen_fd/fopen_with_env_fd -> fopen/fread fallbacks */
	uint32_t last_err_handle;
	uint32_t last_err_mid;
	int32_t  last_err_rc;
	char     last_mod_open[48];
	char     last_unknown_mod[48];
};

void rw_regfs_normalize_path(const char *in, char *out, size_t cap);
bool rw_regfs_extract_version(const char *text, size_t len, char *out, size_t cap);
void rw_regfs_init(struct rw_regfs *vfs, struct rw_ext4_fs *ext4);
int  rw_regfs_fopen(struct rw_regfs *vfs, const char *path, const char *mode, int32_t *fd_out);
int  rw_regfs_fclose(struct rw_regfs *vfs, int32_t fd);
int  rw_regfs_fread(struct rw_regfs *vfs, int32_t fd, uint8_t *dst, uint32_t len,
         uint32_t *nread_out, int32_t *eof_out);
int  rw_regfs_fwrite(struct rw_regfs *vfs, int32_t fd, const uint8_t *src, uint32_t len,
         uint32_t *nwritten_out, int32_t *eof_out);
int  rw_regfs_fgets(struct rw_regfs *vfs, int32_t fd, uint8_t *dst, uint32_t len, int32_t *eof_out);
int  rw_regfs_fseek(struct rw_regfs *vfs, int32_t fd, int32_t off, int32_t whence);
int  rw_regfs_ftell(struct rw_regfs *vfs, int32_t fd, int32_t *pos_out);
int  rw_regfs_flen(struct rw_regfs *vfs, int32_t fd, uint64_t *len_out);
int  rw_regfs_feof(struct rw_regfs *vfs, int32_t fd, int32_t *eof_out);
int  rw_regfs_ftrunc(struct rw_regfs *vfs, int32_t fd, int32_t new_len);
int  rw_regfs_stat(struct rw_regfs *vfs, const char *path, struct rw_apps_std_stat *st_out);
int  rw_regfs_file_exists(struct rw_regfs *vfs, const char *path, uint8_t *exists_out);
int  rw_regfs_opendir(struct rw_regfs *vfs, const char *path, uint64_t *handle_out);
int  rw_regfs_readdir(struct rw_regfs *vfs, uint64_t handle, int32_t *ino_out,
         char name_out[255], int32_t *eof_out);
int  rw_regfs_closedir(struct rw_regfs *vfs, uint64_t handle);
int  rw_regfs_mkdir(struct rw_regfs *vfs, const char *path, int32_t mode);
int  rw_regfs_remove(struct rw_regfs *vfs, const char *path);
int  rw_regfs_rename(struct rw_regfs *vfs, const char *oldp, const char *newp);

/* ---- FastRPC wire codec & reverse-RPC dispatcher (pure C, host-testable) ---- */

int  rw_frpc_pack_invoke_buf(uint32_t sc, const struct rw_frpc_arg *args, uint32_t nbufs,
         uint8_t *slot_buf, size_t slot_cap, uint64_t slot_dma_base,
         uint32_t *out_arg_offs, size_t *pkt_size_out);
bool rw_frpc_unpack_invoke_buf(uint32_t sc, struct rw_frpc_arg *args, uint32_t nbufs,
         const uint8_t *slot_buf, size_t slot_cap, const uint32_t *arg_offs);
int  rw_frpc_sbuf_unpack_in(const uint8_t *in_buf, size_t in_len, uint32_t sc,
         struct rw_frpc_arg *args, uint32_t max_args);
int  rw_frpc_sbuf_pack_out_prepare(uint8_t *out_buf, size_t out_cap, uint32_t sc,
         struct rw_frpc_arg *args, uint32_t max_args, size_t *out_len_out);
int  rw_frpc_dispatch_rev(struct rw_regfs *vfs, struct rw_frpc_rev_stats *stats,
         uint32_t handle, uint32_t sc, const uint8_t *in_buf, size_t in_len,
         uint8_t *out_buf, size_t out_cap, size_t *out_len_out);

/* ---- SM8550 (fuxi) hardware constants & 68-page fuxi_low_pa handshake (0 B new boot-arg) ---- */

#define FUXI_SOC_BASE_PHYS              0x17000000UL    /* SM8550 / fuxi peripheral window */
#define FUXI_APPS_SMMU_PHYS             0x15000000UL    /* apps-smmu@15000000 (reg = 0x100000) */
#define FUXI_APPS_SMMU_SIZE             0x00100000UL

/* sm8550-xiaomi-fuxi.dts compute-cb@10 ("adsprpc-smd"): <0x3e 0x1003 0x80 0x3e 0x1063 0x00> */
#define FUXI_FRPC_SMMU_SID_COUNT        3u
#define FUXI_FRPC_SMMU_SID0             0x1003u
#define FUXI_FRPC_SMMU_SID1             0x1083u
#define FUXI_FRPC_SMMU_SID2             0x1063u
#define FUXI_FRPC_DMA_SID               3ULL            /* SM8550 ADSP compute-cb@10 low-4b SID */

/* fuxi_low_pa layout (68 x 4 KiB = 272 KiB = 0x44000 B total):
 *   +0x00000..+0x03FFF ( 16 KiB): ADSP/MPSS PAS header & cpufreq scratch (unchanged)
 *   +0x04000..+0x13FFF ( 64 KiB): hakios.fuxi_audio.c DMA period buffer (unchanged)
 *   +0x14000..+0x43FFF (192 KiB): hakios.fuxi_sensors.c FastRPC Slot0 (64K) + Slot1 (128K)
 */
#define FUXI_FRPC_LOWPA_OFF             0x14000ULL
#define FUXI_FRPC_LOWPA_SPAN            0x30000u        /* 192 KiB = 64 KiB + 128 KiB */
#define FUXI_FRPC_LOWPA_TOTAL_BYTES     0x44000ULL      /* 68 x 4 KiB pages */
#define FUXI_FRPC_LOWPA_MIN_PAGES       68u
#define FUXI_FRPC_LOWPA_MAGIC           0x4658534E53523639ULL /* "FXSNSR69" written by loader at +0x14000 */
#define FUXI_FRPC_LOWPA_SPAN_U64        0x00030000ULL         /* written by loader at +0x14008 */

struct fuxi_lowpa_window {
	uint64_t dma_pa;        /* fuxi_low_pa + 0x14000 (4 KiB aligned, < 4 GiB) */
	uint64_t map_base;      /* 16 KiB PAGE_SIZE aligned mapping base */
	uint64_t map_off;       /* byte offset within first 16 KiB page (0/4K/8K/12K) */
	uint64_t map_size;      /* 16 KiB PAGE_SIZE rounded mapping span */
};

/* Pure host-testable validators for SM8550 SID list and fuxi_low_pa window/handshake */
bool fuxi_sensors_compute_lowpa_window(uint64_t low_pa, uint64_t page_size,
         struct fuxi_lowpa_window *win_out);
bool fuxi_sensors_verify_lowpa_handshake(uint64_t magic_q0, uint64_t span_q1,
         uint32_t boot_arg_pages, bool force_override);
bool fuxi_sensors_verify_lowpa_strict(uint64_t low_pa, uint32_t boot_arg_pages,
         bool dt_present, uint64_t dt_base, uint64_t dt_size,
         uint64_t magic_q0, uint64_t span_q1, bool latched_header);
int  fuxi_sensors_smmu_plan_descending(const uint32_t *smrs, const uint32_t *s2crs,
         uint32_t count, uint32_t bank, const uint32_t *sids, uint32_t sid_count,
         uint32_t out_slots[4], bool out_reused[4]);
bool fuxi_sensors_phase2_smoke_should_run(uint32_t boot_mode, bool smoke_done,
         bool user_override, uint32_t enable_mask, bool panel_dark, bool svc_online,
         bool accel_disc, bool accel_attr_done, bool als_disc, bool als_attr_done,
         bool deadline_elapsed);
uint32_t fuxi_sensors_sm8550_sid_list(uint32_t out_sids[4]);
uint64_t fuxi_sensors_make_dma_base(uint64_t slot_pa);

#ifdef KERNEL
/* ---- Kernel lifecycle hooks (hardened scoped + routed ADSP/SSC/FastRPC interface) ---- */
typedef void (*hakios_adsp_fastrpc_rx_t)(const uint8_t *data, uint32_t length);

extern int  hakios_adsp_ssc_send(struct ssc_peer peer, const void *data, uint32_t length,
    uint64_t token);
extern int  hakios_adsp_ssc_del_client(uint32_t local_port, uint64_t token);
extern bool hakios_adsp_fastrpc_is_open(void);
extern int  hakios_adsp_fastrpc_send_scoped(const void *data, uint32_t length, uint64_t token);
extern void hakios_adsp_fastrpc_set_rx(hakios_adsp_fastrpc_rx_t cb);

void hakios_fuxi_sensors_adsp_up(void);
void hakios_fuxi_sensors_adsp_down(void);
void hakios_fuxi_sensors_quiesce(void);
void hakios_fuxi_sensors_route(struct ssc_peer peer);
bool hakios_fuxi_sensors_tx_live(uint64_t token);
void hakios_fuxi_sensors_rx(uint32_t from_node, uint32_t from_port, uint32_t to_port,
    const uint8_t *data, uint32_t length);
void hakios_fuxi_sensors_panel_wake(void);
#endif

#endif /* _BSD_DEV_HAKIOS_FUXI_SENSORS_H_ */
