/* On 20F66 the registration setter first removes an optional marker. When
 * the marker is absent, Foundation can still spend seconds waiting for the
 * ObjC initialization of NSFilesystemItemRemoveOperation. The setter passes
 * no NSError and discards the BOOL, then enables registration normally. */
#include <errno.h>

static BOOL (*sb_native_remove_item)(id, SEL, id, id *);

static BOOL
sb_remove_registration_cookie(id self, SEL cmd, id path, id *error)
{
    static const char cookie[] = "/var/mobile/SBNetworkRegistrationCookie";
    if ((uintptr_t)__builtin_return_address(0) == slide + 0x1c4b29a80UL &&
        error == NULL && path != nil && pthread_main_np()) {
        char file[sizeof("/private") + sizeof(cookie)];
        struct stat info;
        int saved_errno = errno;
        if (CFStringGetFileSystemRepresentation((CFStringRef)path, file, sizeof(file)) &&
            (!strcmp(file, cookie) || !strcmp(file, "/private/var/mobile/SBNetworkRegistrationCookie")) &&
            lstat(file, &info) == -1 && errno == ENOENT &&
            !((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("delegate"))) {
            if (az_boot_on) say("az-radio-cookie: absent=1\n");
            errno = saved_errno;
            return NO;
        }
        errno = saved_errno;
    }
    return sb_native_remove_item(self, cmd, path, error);
}

static void
sb_install_registration_cookie_check(void)
{
    Class phone = objc_getClass("SBTelephonyManager");
    Class files = objc_getClass("NSFileManager");
    Method setter = phone ? class_getInstanceMethod(phone, sel_registerName("setNetworkRegistrationEnabled:")) : NULL;
    Method remove = files ? class_getInstanceMethod(files, sel_registerName("removeItemAtPath:error:")) : NULL;
    /* Pin both methods and the exact null error argument, call, and discard. */
    static const uint32_t site[] = { 0xd2800003, 0x9425fe51, 0x955830a0 };
    if (!setter || !remove || method_getNumberOfArguments(remove) != 4 ||
        (uintptr_t)method_getImplementation(setter) != slide + 0x1c4b29a24UL ||
        (uintptr_t)method_getImplementation(remove) != slide + 0x1811ab5bcUL ||
        memcmp((const void *)(slide + 0x1c4b29a78UL), site, sizeof(site)))
        return;
    sb_native_remove_item = (BOOL (*)(id, SEL, id, id *))method_getImplementation(remove);
    method_setImplementation(remove, (IMP)sb_remove_registration_cookie);
}
