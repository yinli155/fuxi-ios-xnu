/* In 20F66 SBTelephonyManager sends +sharedAVSystemController once purely to
 * initialize it. ARC discards the result and the next call obtains RTTSettings.
 * Only this unused-result call can run concurrently with desktop setup. */
static id (*native_audio_warmup)(id, SEL);
static int audio_warmup_submitted;

static id
schedule_audio_warmup(id receiver, SEL selector)
{
    if ((uintptr_t)__builtin_return_address(0) != slide + 0x1c4b264a4UL ||
        !pthread_main_np() || __atomic_exchange_n(&audio_warmup_submitted, 1, __ATOMIC_RELAXED))
        return native_audio_warmup(receiver, selector);

    uint64_t queued = az_boot_on ? az_boot_us() : 0;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        uint64_t begin = az_boot_on ? az_boot_us() : 0;
        id controller = native_audio_warmup(receiver, selector);
        if (az_boot_on) {
            say("az-audio-warm: queued=%llu begin=%llu end=%llu worker=%d controller=%d\n",
                queued, begin, az_boot_us(), !pthread_main_np(), controller != nil);
        }
    });
    return nil; /* The verified caller discards the return value. */
}

static void
install_audio_warmup(void)
{
    Class audio = objc_getClass("AVSystemController");
    Class phone = objc_getClass("SBTelephonyManager");
    SEL alias = sel_registerName("sharedAVSystemController");
    Method getter = audio ? class_getClassMethod(audio, alias) : NULL;
    Method init = phone ? class_getInstanceMethod(phone,
        sel_registerName("initWithStateProvider:wifiDomain:bluetoothController:")) : NULL;
    if (!getter || !init || method_getNumberOfArguments(getter) != 2)
        return;
    char type[16] = {0};
    method_getReturnType(getter, type, sizeof(type));
    if (type[0] != '@' || (uintptr_t)method_getImplementation(getter) != slide + 0x195a5f7f4UL)
        return;
    /* The r510 profiler may already wrap the initializer. Install this check
     * before installing that profiler so both checks see the original code. */
    if ((uintptr_t)method_getImplementation(init) != slide + 0x1c4b2611cUL)
        return;
    static const uint32_t call_and_discard[] = {
        0x9426a100, 0xaa1d03fd, 0x95583e9a, 0x940003a3, 0x9426a164
    };
    if (memcmp((const void *)(slide + 0x1c4b264a0UL), call_and_discard, sizeof(call_and_discard)))
        return;
    native_audio_warmup = (id (*)(id, SEL))method_getImplementation(getter);
    method_setImplementation(getter, (IMP)schedule_audio_warmup);
}
