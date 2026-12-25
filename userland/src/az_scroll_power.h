/* The battery manager updates these sysctls on each DSP report. The powerd
 * registry export is throttled to 30 seconds. Log after the gesture. */
#ifndef AZ_SCROLL_POWER_H
#define AZ_SCROLL_POWER_H
#include <IOKit/IOKitLib.h>
#include <pthread.h>
#include <sys/qos.h>

struct az_dsp_cache {
    int mv, ma, temperature, usb, charging, soc, dsp, present;
};
struct az_gauge_read {
    uint64_t lo, hi;
    struct az_dsp_cache values;
    bool ok;
    uint64_t registry_lo, registry_hi;
    int charge_mah, batt_mv, usb_online, usb_mv, usb_ma;
    bool registry_ok;
};
struct az_scroll_power {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_t thread;
    bool active, stop;
    unsigned count;
    struct az_gauge_read reads[48];
};

static bool az_gauge_int(const char *name, int *out)
{
    size_t len=sizeof(*out);
    return sysctlbyname(name,out,&len,NULL,0)==0 && len==sizeof(*out);
}

static bool az_gauge_fields(struct az_dsp_cache *out)
{
    return az_gauge_int("kern.hakios.battery_from_dsp",&out->dsp) && out->dsp==1 &&
        az_gauge_int("kern.hakios.battery_present",&out->present) && out->present==1 &&
        az_gauge_int("kern.hakios.battery_voltage_mv",&out->mv) && out->mv>0 &&
        az_gauge_int("kern.hakios.battery_current_ma",&out->ma) &&
        az_gauge_int("kern.hakios.battery_temperature_c",&out->temperature) &&
        az_gauge_int("kern.hakios.battery_charger_present",&out->usb) &&
        az_gauge_int("kern.hakios.battery_charging",&out->charging) &&
        az_gauge_int("kern.hakios.battery_soc",&out->soc);
}

static void az_read_gauge(struct az_gauge_read *r)
{
    struct az_dsp_cache check={0};
    r->lo = now_us();
    r->ok = az_gauge_fields(&r->values) && az_gauge_fields(&check) &&
        memcmp(&check,&r->values,sizeof(check))==0;
    r->hi = now_us();
}

static bool az_registry_number(CFDictionaryRef dict, CFStringRef key, int *value)
{
    CFTypeRef item=CFDictionaryGetValue(dict,key);
    return item && CFGetTypeID(item)==CFNumberGetTypeID() &&
        CFNumberGetValue((CFNumberRef)item,kCFNumberIntType,value);
}

static void az_read_supply(io_service_t service, struct az_gauge_read *r)
{
    CFMutableDictionaryRef props=NULL;
    r->registry_lo=now_us();
    if (service && IORegistryEntryCreateCFProperties(service,&props,kCFAllocatorDefault,0)==KERN_SUCCESS && props) {
        CFTypeRef connected=CFDictionaryGetValue(props,CFSTR("ExternalConnected"));
        CFTypeRef adapter=CFDictionaryGetValue(props,CFSTR("AdapterDetails"));
        if (connected && CFGetTypeID(connected)==CFBooleanGetTypeID()) {
            r->usb_online=CFBooleanGetValue((CFBooleanRef)connected);
            bool have_usb=!r->usb_online || (adapter && CFGetTypeID(adapter)==CFDictionaryGetTypeID() &&
                az_registry_number((CFDictionaryRef)adapter,CFSTR("AdapterVoltage"),&r->usb_mv) &&
                az_registry_number((CFDictionaryRef)adapter,CFSTR("Current"),&r->usb_ma));
            r->registry_ok=az_registry_number(props,CFSTR("AppleRawCurrentCapacity"),&r->charge_mah) &&
                az_registry_number(props,CFSTR("Voltage"),&r->batt_mv) && have_usb;
        }
    }
    if (props) CFRelease(props);
    r->registry_hi=now_us();
}

static void *az_scroll_power_worker(void *arg)
{
    struct az_scroll_power *s = arg;
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY,0);
    io_service_t service=IOServiceGetMatchingService(0,IOServiceMatching("IOPMPowerSource"));
    uint64_t next=now_us();
    pthread_mutex_lock(&s->mutex);
    while (!s->stop && s->count < sizeof(s->reads)/sizeof(s->reads[0])) {
        uint64_t t=now_us();
        if (t < next) {
            uint64_t remaining=next-t;
            struct timespec delay={(time_t)(remaining/1000000),(long)(remaining%1000000)*1000};
            int rc=pthread_cond_timedwait_relative_np(&s->cond,&s->mutex,&delay);
            if (rc && rc!=ETIMEDOUT) break;
            continue;
        }
        pthread_mutex_unlock(&s->mutex);
        struct az_gauge_read *r=&s->reads[s->count++];
        az_read_gauge(r);
        az_read_supply(service,r);
        pthread_mutex_lock(&s->mutex);
        next += 2000000u;
        if (now_us()>=next) next=now_us()+2000000u;
    }
    pthread_mutex_unlock(&s->mutex);
    if (service) IOObjectRelease(service);
    return NULL;
}

static void az_start_scroll_power(struct az_scroll_power *s)
{
    if (pthread_mutex_init(&s->mutex,NULL)) return;
    if (!pthread_cond_init(&s->cond,NULL)) {
        if (!pthread_create(&s->thread,NULL,az_scroll_power_worker,s)) {
            s->active = true;
            return;
        }
        pthread_cond_destroy(&s->cond);
    }
    pthread_mutex_destroy(&s->mutex);
}

static void az_end_scroll_power(struct az_scroll_power *s, const char *scene)
{
    if (s->active) {
        pthread_mutex_lock(&s->mutex);
        s->stop=true;
        pthread_cond_signal(&s->cond);
        pthread_mutex_unlock(&s->mutex);
        pthread_join(s->thread,NULL);
        pthread_cond_destroy(&s->cond);
        pthread_mutex_destroy(&s->mutex);
    }
    for (unsigned i=0; i<s->count; ++i) {
        const struct az_gauge_read *r=&s->reads[i];
        const struct az_dsp_cache *v=&r->values;
        printf("az-drag-gauge: scene=%s i=%u lo=%llu hi=%llu ok=%d mv=%d ma=%d temp_c=%d usb=%d charging=%d soc=%d\n",
               scene,i,r->lo,r->hi,r->ok,v->mv,v->ma,v->temperature,v->usb,v->charging,v->soc);
        printf("az-drag-supply: scene=%s i=%u lo=%llu hi=%llu ok=%d charge_mah=%d batt_mv=%d usb=%d usb_mv=%d usb_ma=%d\n",
               scene,i,r->registry_lo,r->registry_hi,r->registry_ok,r->charge_mah,
               r->batt_mv,r->usb_online,r->usb_mv,r->usb_ma);
    }
    printf("az-drag-gauge-end: scene=%s reads=%u\n",scene,s->count);
}
#endif
