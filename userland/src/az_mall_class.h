#ifndef AZ_MALL_CLASS_H
#define AZ_MALL_CLASS_H

#include <stdbool.h>
#include <string.h>

/* Objective-C and Swift class names can include a module or an acronym
 * prefix, e.g. AWEECMallView. Small, Mallard and ShopMallard are unrelated. */
static bool az_mall_class_name(const char *name)
{
    if (!name) return false;
    const char *tokens[] = {"Mall", "ShoppingHome", "mall", "shoppinghome"};
    for (unsigned i = 0; i < sizeof(tokens) / sizeof(tokens[0]); ++i) {
        size_t length = strlen(tokens[i]);
        for (const char *p = name; (p = strstr(p, tokens[i])); ++p) {
            char next = p[length];
            if (next >= 'a' && next <= 'z') continue;
            if (i < 2 || p == name || p[-1] == '.' || p[-1] == '_') return true;
        }
    }
    return false;
}

#endif
