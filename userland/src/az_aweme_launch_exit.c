/* This translation unit is linked last, after the application's support code. */
extern void az_aweme_cost_leave(void) __attribute__((visibility("hidden")));
__attribute__((constructor)) static void az_aweme_last_constructor(void)
{
    az_aweme_cost_leave();
}
