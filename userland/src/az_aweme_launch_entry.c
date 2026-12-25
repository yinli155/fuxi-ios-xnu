/* Linked before this port's application support objects in the diagnostic build. */
extern void az_aweme_cost_enter(void) __attribute__((visibility("hidden")));
__attribute__((constructor)) static void az_aweme_first_constructor(void)
{
    az_aweme_cost_enter();
}
