/* Runs on the app's main queue only when a diagnostic requests a UI witness. */
#include <notify.h>
#include <dispatch/dispatch.h>
#import <UIKit/UIApplication.h>
#import <UIKit/UIWindow.h>
#import <UIKit/UIWindowScene.h>
#import <UIKit/UIAccessibility.h>
#import <UIKit/UIAccessibilityIdentification.h>
#import <UIKit/UITableView.h>
#import <UIKit/UICollectionView.h>

static BOOL az_comment_name(NSString *text) {
    return [text isKindOfClass:NSString.class] &&
        ([text localizedCaseInsensitiveContainsString:@"comment"] || [text containsString:@"评论"]);
}

/* Mode 0: hit-tested feed action. Mode 1: bit 0 = populated list, bit 1 = a
 * large, frontmost comment-specific panel (even while its list is empty). */
static uint32_t az_comment_view(UIView *v, UIWindow *w, BOOL want_list, BOOL comment_parent,
    unsigned depth, unsigned *budget) {
    if (!*budget || depth > 48 || v.hidden || v.alpha < 0.05) return 0;
    --*budget;
    NSString *name = NSStringFromClass(v.class);
    BOOL related = az_comment_name(name) || az_comment_name(v.accessibilityIdentifier);
    CGRect box = [v convertRect:v.bounds toView:w];
    CGPoint pt = CGPointMake(CGRectGetMidX(box), CGRectGetMidY(box));
    uint32_t result = 0;
    if (want_list && (related || comment_parent)) {
        CGRect visible = CGRectIntersection(box, w.bounds);
        if (!CGRectIsNull(visible) && visible.size.width > w.bounds.size.width * 0.55 &&
            visible.size.height > w.bounds.size.height * 0.15) {
            UIView *hit = [w hitTest:CGPointMake(CGRectGetMidX(visible), CGRectGetMidY(visible)) withEvent:nil];
            if (hit && (hit == v || [hit isDescendantOfView:v])) {
                if (related && ([name localizedCaseInsensitiveContainsString:@"panel"] ||
                    [name localizedCaseInsensitiveContainsString:@"list"] ||
                    [name localizedCaseInsensitiveContainsString:@"sheet"])) result |= 2u;
                if (([v isKindOfClass:UITableView.class] && ((UITableView *)v).visibleCells.count) ||
                    ([v isKindOfClass:UICollectionView.class] && ((UICollectionView *)v).visibleCells.count)) return result | 1u;
            }
        }
    }
    if (!want_list && CGRectContainsPoint(w.bounds, pt) && w.bounds.size.width > 0 && w.bounds.size.height > 0) {
        CGFloat x = (pt.x - CGRectGetMinX(w.bounds)) / w.bounds.size.width;
        CGFloat y = (pt.y - CGRectGetMinY(w.bounds)) / w.bounds.size.height;
        if (x > 0.70 && y > 0.25 && y < 0.90 && box.size.width < w.bounds.size.width * 0.28 &&
            box.size.height < w.bounds.size.height * 0.18 && box.size.width >= 12 && box.size.height >= 12 &&
            (az_comment_name(v.accessibilityLabel) || az_comment_name(v.accessibilityIdentifier) || related)) {
            UIView *hit = [w hitTest:pt withEvent:nil];
            if (hit && (hit == v || [hit isDescendantOfView:v] || [v isDescendantOfView:hit]))
                return ((uint32_t)(x * 65535.0 + 0.5) << 16) | (uint32_t)(y * 65535.0 + 0.5);
        }
    }
    for (UIView *child in v.subviews.reverseObjectEnumerator) {
        uint32_t found = az_comment_view(child, w, want_list, comment_parent || related, depth + 1, budget);
        if (!want_list && found) return found;
        result |= found;
        if (want_list && (result & 1u)) return result;
    }
    return result;
}

static uint32_t az_comment_window(UIWindow *w, BOOL list, unsigned *budget) {
    if (w.hidden || w.alpha < 0.05 || w.windowLevel != UIWindowLevelNormal) return 0;
    return az_comment_view(w,w,list,NO,0,budget);
}

void az_register_comment_probe(void) {
    const char *q = "com.hakios.az.aweme.comment.query", *r = "com.hakios.az.aweme.comment.reply";
    int reply, token;
    if (notify_register_check(r, &reply) != NOTIFY_STATUS_OK) return;
    if (notify_register_dispatch(q, &token, dispatch_get_main_queue(), ^(int t){
        uint64_t req;
        if (notify_get_state(t, &req) != NOTIFY_STATUS_OK || !(req >> 32)) return;
        uint32_t result = 0;
        UIApplication *app = UIApplication.sharedApplication;
        if (app.applicationState == UIApplicationStateActive) {
            BOOL visited = NO, list = (uint32_t)req == 1;
            for (UIScene *scene in app.connectedScenes) {
                if (scene.activationState != UISceneActivationStateForegroundActive || ![scene isKindOfClass:UIWindowScene.class]) continue;
                NSArray<UIWindow *> *windows = ((UIWindowScene *)scene).windows;
                /* The action stays in the key window. The modal can be a separate normal-level window. */
                unsigned budget = 2000;
                for (unsigned pass=0; pass<(list?2u:1u) && budget; pass++) {
                    for (UIWindow *w in windows.reverseObjectEnumerator) {
                        if ((pass==0) != w.isKeyWindow || w.hidden || w.windowLevel!=UIWindowLevelNormal) continue;
                        visited=YES;
                        result |= az_comment_window(w,list,&budget);
                        if (!budget || (!list && result) || (list && (result & 1u))) break;
                    }
                    if ((!list && result) || (list && (result & 1u))) break;
                }
                if (result) break;
            }
            if (!visited) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                UIWindow *w = app.keyWindow;
#pragma clang diagnostic pop
                unsigned budget = 1400;
                if (w && !w.hidden && w.windowLevel == UIWindowLevelNormal)
                    result = az_comment_window(w,list,&budget);
            }
        }
        notify_set_state(reply, (req & UINT64_C(0xffffffff00000000)) | result);
    }) != NOTIFY_STATUS_OK) notify_cancel(reply);
}
