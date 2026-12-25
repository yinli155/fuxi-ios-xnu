/* On-demand witnesses for the Mall navigation tab and one visible scroll view.
 * Requests run on main, outside the timed gesture. Only positions leave the app. */
#import <UIKit/UIKit.h>
#include <notify.h>
#include <math.h>
#include <mach/mach_time.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include "az_mall_class.h"
#include "az_mall_gesture.h"

enum { max_mall_ancestors = 8 };
static __weak UIScrollView *mall_scrolls[max_mall_ancestors];
static CGFloat mall_start_y[max_mall_ancestors];
static __weak UIResponder *mall_owner;
static unsigned mall_count;
static int mall_selected = -1;
static unsigned mall_ray;
static __weak UIWindow *mall_window;
static __weak UIScrollView *mall_header_goods;
static BOOL mall_rebind_goods;
static int mall_pan_token = -1;
static int mall_hit_token = -1;
static uint32_t mall_observation;
static uint32_t mall_states[max_mall_ancestors], mall_distances[max_mall_ancestors];
static BOOL mall_proven;
static uint32_t mall_saved_pan;
static uint32_t mall_busy_detail;
_Static_assert(UIGestureRecognizerStatePossible == 0 && UIGestureRecognizerStateEnded == 3,
               "gesture states used by az_mall_can_arm");

static uint64_t mall_now_us(void)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t ticks=mach_absolute_time();
    return ((ticks/tb.denom)*tb.numer + (ticks%tb.denom)*tb.numer/tb.denom)/1000;
}

/* Observe the scroll view's own recognizer only while a test stroke is
 * armed. A carousel, pull-to-refresh, or pre-existing fling cannot supply
 * a completed upward pan on the selected goods list. */
@interface AZMallPanWitness : NSObject {
    __weak UIScrollView *_list;
    __weak UIScrollView *_outer;
    __weak UIWindow *_window;
    uint32_t _tag;
    unsigned _slot;
    CGFloat _beginOffset, _beginTop, _beginBottom, _upward;
    CGFloat _outerStart, _outerTop, _outerBottom;
    CGPoint _firstLocation;
    BOOL _began, _changed, _invalid, _haveLocation, _advancedInBounds;
    unsigned _settleChecks;
}
- (instancetype)initWithSlot:(unsigned)slot window:(UIWindow *)window tag:(uint32_t)tag;
- (void)finish:(uint32_t)proof;
- (void)expire;
@end

static NSMutableArray<AZMallPanWitness *> *activeMallPans;

@implementation AZMallPanWitness
- (instancetype)initWithSlot:(unsigned)slot window:(UIWindow *)window tag:(uint32_t)tag
{
    if ((self = [super init])) {
        UIScrollView *list=mall_scrolls[slot];
        _list = list;
        _slot = slot;
        _window = window;
        _tag = tag;
        [list.panGestureRecognizer addTarget:self action:@selector(observe:)];
        mall_states[slot] = 0x80u;
    }
    return self;
}

- (void)finish:(uint32_t)proof
{
    if (_tag != mall_observation || ![activeMallPans containsObject:self]) return;
    uint32_t tag = _tag;
    unsigned slot = _slot;
    [_list.panGestureRecognizer removeTarget:self action:@selector(observe:)];
    [activeMallPans removeObjectIdenticalTo:self];
    if (mall_proven) return;
    if (proof) {
        mall_proven=YES;
        mall_selected=(int)slot;
        mall_saved_pan=proof;
        mall_states[slot] |= 0x8000u;
    }
    if (proof || !activeMallPans.count)
        notify_set_state(mall_pan_token, ((uint64_t)tag << 32) | proof);
}

- (unsigned)inRangeAdvance:(UIScrollView *)list
{
    return az_mall_in_range_advance(_beginOffset, _beginTop, _beginBottom, list.contentOffset.y,
        -list.adjustedContentInset.top, list.contentSize.height-list.bounds.size.height+list.adjustedContentInset.bottom);
}

- (void)expire
{
    if (_tag != mall_observation || ![activeMallPans containsObject:self]) return;
    mall_states[_slot] |= 0x10000u;
    [self finish:0];
}

- (void)verifySettledOffsetUntil:(uint64_t)deadline
{
    if (_tag!=mall_observation || ![activeMallPans containsObject:self]) return;
    UIScrollView *list=_list;
    const BOOL bound=list && mall_owner && mall_window && list.window==_window && _window==mall_window &&
        _slot<mall_count && mall_scrolls[_slot]==list && (mall_selected<0 || (int)_slot==mall_selected);
    const double y=list.contentOffset.y, top=-list.adjustedContentInset.top;
    const double bottom=list.contentSize.height-list.bounds.size.height+list.adjustedContentInset.bottom;
    UIPanGestureRecognizer *pan=list.panGestureRecognizer;
    const uint64_t now=mall_now_us();
    const unsigned advance=az_mall_in_range_advance(_beginOffset,_beginTop,_beginBottom,y,top,bottom);
    enum az_mall_settle_result result=az_mall_settle_sample(y,top,bottom,advance,list.tracking,
        list.dragging,list.decelerating,(unsigned)pan.numberOfTouches,(unsigned)pan.state,
        list.refreshControl.isRefreshing,now>=deadline);
    ++_settleChecks;
    if (!bound || _settleChecks==1 || result!=AZ_SETTLE_WAIT) {
        int fd=open("/dev/console",O_WRONLY|O_CLOEXEC|O_NOCTTY);
        if (fd>=0) {
            dprintf(fd,"az-mall-settle: tag=%u slot=%u n=%u at=%llu bound=%d result=%u "
                    "start=%.2f oldtop=%.2f oldbottom=%.2f y=%.2f top=%.2f bottom=%.2f "
                    "advance=%u state=%u touches=%u tracking=%d dragging=%d coasting=%d\n",
                    _tag,_slot,_settleChecks,(unsigned long long)now,bound,(unsigned)result,
                    (double)_beginOffset,(double)_beginTop,(double)_beginBottom,y,top,bottom,advance,
                    (unsigned)pan.state,(unsigned)pan.numberOfTouches,list.tracking,list.dragging,list.decelerating);
            close(fd);
        }
    }
    if (bound && result==AZ_SETTLE_ADVANCED) {
        mall_states[_slot] |= 0x4000u;
        [self finish:az_mall_completed_pan((unsigned)lround(_upward),advance)];
    } else if (!bound || result!=AZ_SETTLE_WAIT) {
        [self finish:0];
    } else {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 32*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
            [self verifySettledOffsetUntil:deadline];
        });
    }
}

- (void)observe:(UIPanGestureRecognizer *)pan
{
    UIScrollView *list = _list;
    UIWindow *window = _window;
    if (!list || !window || list.window != window || pan != list.panGestureRecognizer ||
        window != mall_window || (mall_selected >= 0 && mall_scrolls[mall_selected] != list)) {
        [self finish:0];
        return;
    }
    UIGestureRecognizerState state = pan.state;
    mall_states[_slot] |= (1u << state);
    if (state == UIGestureRecognizerStateCancelled || state == UIGestureRecognizerStateFailed) {
        [self finish:0];
        return;
    }
    if (state == UIGestureRecognizerStateBegan) {
        /* Measure the scrollable parent independently. Its movement never
         * counts toward the selected product list's pan receipt. */
        for (UIView *v=list.superview; v && v!=window; v=v.superview) {
            if (![v isKindOfClass:UIScrollView.class]) continue;
            UIScrollView *s=(UIScrollView *)v;
            if (!s.scrollEnabled || s.contentSize.height<=s.bounds.size.height) continue;
            _outer=s;
            _outerStart=s.contentOffset.y;
            _outerTop=-s.adjustedContentInset.top;
            _outerBottom=s.contentSize.height-s.bounds.size.height+s.adjustedContentInset.bottom;
            break;
        }
        _began = YES;
        _beginOffset = list.contentOffset.y;
        _beginTop = -list.adjustedContentInset.top;
        _beginBottom = list.contentSize.height-list.bounds.size.height+list.adjustedContentInset.bottom;
    }
    if (pan.numberOfTouches > 1) _invalid=YES;
    if (!_haveLocation && _began && (state==UIGestureRecognizerStateBegan || state==UIGestureRecognizerStateChanged)) {
        _firstLocation = [pan locationInView:window];
        _haveLocation = pan.numberOfTouches == 1 && isfinite(_firstLocation.x) && isfinite(_firstLocation.y);
    }
    if (!(_began && isfinite(_beginOffset))) return;
    if (state == UIGestureRecognizerStateChanged) _changed = YES;
    if (list.refreshControl.isRefreshing || list.contentOffset.y + list.adjustedContentInset.top < -2)
        _invalid = YES;
    if (!_changed || _upward < AZ_MALL_MIN_ADVANCE || state == UIGestureRecognizerStateEnded) {
        CGPoint travel = [pan translationInView:window];
        if (_haveLocation && pan.numberOfTouches == 1) {
            CGPoint at = [pan locationInView:window];
            travel = CGPointMake(at.x - _firstLocation.x, at.y - _firstLocation.y);
        }
        if (!isfinite(travel.x) || !isfinite(travel.y) || travel.y > 4) _invalid = YES;
        if (-travel.y > fabs(travel.x)) _upward = fmax(_upward, -travel.y);
    }
    CGFloat advance = list.contentOffset.y - _beginOffset;
    unsigned inside=[self inRangeAdvance:list];
    if (state==UIGestureRecognizerStateChanged && inside) _advancedInBounds=YES;
    BOOL refresh = list.refreshControl.isRefreshing || list.contentOffset.y + list.adjustedContentInset.top < -2;
    if (_invalid) mall_states[_slot] |= 0x100u;
    if (refresh) mall_states[_slot] |= 0x200u;
    NSInteger travelQ = isfinite(_upward) ? lround(fmin(32767.0,fmax(0.0,_upward))) : 0;
    NSInteger advanceQ = isfinite(advance) ? lround(fmin(32767.0,fmax(-32768.0,advance))) : 0;
    mall_distances[_slot] = ((uint32_t)travelQ << 16) | (uint16_t)advanceQ;
    if (state != UIGestureRecognizerStateEnded) return;
    UIScrollView *outer=_outer;
    if (!inside && outer && outer.window==window && [list isDescendantOfView:outer]) {
        const CGFloat y=outer.contentOffset.y;
        const CGFloat bottom=outer.contentSize.height-outer.bounds.size.height+outer.adjustedContentInset.bottom;
        const unsigned distance=az_mall_in_range_advance(_outerStart,_outerTop,_outerBottom,
            y,-outer.adjustedContentInset.top,bottom);
        int fd=open("/dev/console",O_WRONLY|O_CLOEXEC|O_NOCTTY);
        if (fd>=0) {
            dprintf(fd,"az-mall-outer: tag=%u slot=%u finger=%ld goods=%.1f parent_start=%.1f parent_end=%.1f parent_forward=%u parent_room=%.1f\n",
                _tag,_slot,(long)travelQ,(double)advance,(double)_outerStart,(double)y,distance,(double)(bottom-y));
            close(fd);
        }
    }
    if (!_haveLocation) mall_states[_slot] |= 0x400u;
    if (!inside) mall_states[_slot] |= 0x800u;
    if (_advancedInBounds) mall_states[_slot] |= 0x1000u;
    if (_slot >= mall_count || mall_scrolls[_slot] != list) mall_states[_slot] |= 0x20000u;
    if (_changed && _haveLocation && !_invalid && _slot<mall_count && mall_scrolls[_slot]==list &&
        isfinite(_upward) && _upward>=AZ_MALL_MIN_ADVANCE && _upward<=32767) {
        if (inside) {
            [self finish:az_mall_completed_pan((unsigned)lround(_upward),inside)];
            return;
        }
        /* UIKit may deliver Ended while the bottom spring still overhangs.
         * Require real in-bounds motion before release AND after the bounce. */
        if (_advancedInBounds && list.contentOffset.y>list.contentSize.height-list.bounds.size.height+
                list.adjustedContentInset.bottom) {
            mall_states[_slot] |= 0x2000u;
            uint64_t deadline=mall_now_us()+550000u;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,32*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
                [self verifySettledOffsetUntil:deadline];
            });
            return;
        }
    }
    [self finish:0];
}
@end

static BOOL mall_label(NSString *label)
{
    return [label isEqualToString:@"商城"] || [label isEqualToString:@"抖音商城"];
}

static id mall_page(UIView *hit, UIWindow *window)
{
    id page=nil;
    unsigned depth=0;
    for (UIResponder *r=hit; r && r!=window && depth++<160; r=r.nextResponder) {
        if (!az_mall_class_name(NSStringFromClass([r class]).UTF8String)) continue;
        UIView *view=[r isKindOfClass:UIViewController.class] ? ((UIViewController *)r).viewIfLoaded :
            [r isKindOfClass:UIView.class] ? (UIView *)r : nil;
        if (!view || view.window!=window || !(hit==view || [hit isDescendantOfView:view])) continue;
        CGRect rect=CGRectIntersection(window.bounds,[view convertRect:view.bounds toView:window]);
        if (rect.size.width>=window.bounds.size.width*0.65 && rect.size.height>=window.bounds.size.height*0.35)
            page=r;
    }
    return page;
}

static CGPoint ray_point(UIWindow *w, unsigned x, unsigned y)
{
    id<UICoordinateSpace> screen=w.screen.fixedCoordinateSpace;
    CGRect b=screen.bounds;
    CGPoint p=CGPointMake(CGRectGetMinX(b)+CGRectGetWidth(b)*x/100.0,CGRectGetMinY(b)+CGRectGetHeight(b)*y/100.0);
    return [w convertPoint:p fromCoordinateSpace:screen];
}

/* A sticky tab or supplementary header can sit in front of a collection
 * with visible cells. Require the actual hit view to be inside a cell, or
 * inside the content scroll view of a web shop. Inspect no cell content. */
static BOOL item_hit(UIView *hit, UIScrollView *scroll)
{
    if (!(hit==scroll || [hit isDescendantOfView:scroll])) return NO;
    if ([scroll isKindOfClass:UITableView.class] || [scroll isKindOfClass:UICollectionView.class]) {
        for (UIView *v=hit; v && v!=scroll; v=v.superview) {
            if ([v isKindOfClass:UICollectionViewCell.class] && [scroll isKindOfClass:UICollectionView.class])
                return [(UICollectionView *)scroll indexPathForCell:(UICollectionViewCell *)v]!=nil;
            if ([v isKindOfClass:UITableViewCell.class] && [scroll isKindOfClass:UITableView.class])
                return [(UITableView *)scroll indexPathForCell:(UITableViewCell *)v]!=nil;
        }
        return NO;
    }
    Class webView=NSClassFromString(@"WKWebView");
    return webView && [scroll.superview isKindOfClass:webView] && hit!=scroll;
}

/* Recheck the route immediately before finger-down. Sticky views and
 * carousels can move into a previously good column as new items load. */
static inline void mall_note(uint32_t *flags, uint32_t bits)
{
    if (flags) *flags |= bits;
}

static BOOL goods_path_open(UIWindow *w, UIResponder *page, UIScrollView *list, unsigned index, uint32_t *flags)
{
    if (!page || list.window!=w || !list.scrollEnabled || !list.panGestureRecognizer.enabled) return NO;
    mall_note(flags, AZ_MALL_GESTURE_ENABLED);
    if (list.refreshControl.isRefreshing || list.contentOffset.y+list.adjustedContentInset.top < -2.0) {
        mall_note(flags, AZ_MALL_REFRESH);
        return NO;
    }
    CGFloat remaining=list.contentSize.height-list.bounds.size.height+list.adjustedContentInset.bottom-list.contentOffset.y;
    if (!isfinite(remaining) || remaining<AZ_MALL_MIN_ADVANCE) {
        mall_note(flags, AZ_MALL_NO_ROOM);
        return NO;
    }
    mall_note(flags, AZ_MALL_RANGE);
    const struct az_mall_ray r=az_mall_rays[index];
    const unsigned y[]={r.down,(r.down+r.up)/2,r.up};
    UIScrollView *goods=nil;
    BOOL goods_at_mid=NO;
    CGPoint midpoint=CGPointZero;
    for (unsigned i=0; i<sizeof(y)/sizeof(y[0]); ++i) {
        CGPoint point=ray_point(w,r.x,y[i]);
        UIView *hit=[w hitTest:point withEvent:nil];
        BOOL on_list=hit && (hit==list || [hit isDescendantOfView:list]);
        if (!i && !on_list) { mall_note(flags,AZ_MALL_NO_DOWN_ITEM); return NO; }
        if (on_list) mall_note(flags,AZ_MALL_ON_LIST);
        if (!hit || mall_page(hit,w)!=page) { mall_note(flags,AZ_MALL_OTHER_PAGE); return NO; }
        mall_note(flags, AZ_MALL_SAME_OWNER);
        BOOL inside_list=YES;
        uint32_t obstacles=0;
        for (UIView *v=hit; v && v!=w; v=v.superview) {
            if (v==list) inside_list=NO;
            if ([v isKindOfClass:UIRefreshControl.class]) {
                obstacles |= AZ_MALL_REFRESH;
                break;
            }
            if ([v isKindOfClass:UISlider.class] ||
                (!on_list && [v isKindOfClass:UIControl.class])) {
                obstacles |= AZ_MALL_CONTROL;
            }
            if (![v isKindOfClass:UIScrollView.class]) continue;
            UIScrollView *s=(UIScrollView *)v;
            if (!i && !goods && (inside_list || v==list) && item_hit(hit,s)) goods=s;
            if (s.refreshControl.isRefreshing || s.contentOffset.y+s.adjustedContentInset.top < -2.0) {
                obstacles |= AZ_MALL_REFRESH;
                break;
            }
            if (inside_list && s.scrollEnabled && s.panGestureRecognizer.enabled &&
                (s.alwaysBounceHorizontal ||
                 s.contentSize.width+s.adjustedContentInset.left+s.adjustedContentInset.right > s.bounds.size.width+2) &&
                !s.alwaysBounceVertical &&
                s.contentSize.height+s.adjustedContentInset.top+s.adjustedContentInset.bottom <= s.bounds.size.height+2) {
                obstacles |= AZ_MALL_CAROUSEL;
            }
        }
        BOOL item=goods && (!i || item_hit(hit,goods));
        /* The original touched view keeps its pan as the finger passes a
         * decoration or section header. Retain the page, both list bounds
         * and obstruction checks. No candidate is scored here. */
        BOOL within_goods=i && goods && CGRectContainsPoint(goods.bounds,[goods convertPoint:point fromView:w]) &&
            CGRectContainsPoint(list.bounds,[list convertPoint:point fromView:w]);
        if (i==1) {
            midpoint=point;
            goods_at_mid=item || within_goods;
        } else if (i==2 && goods && goods_at_mid && !within_goods && !item) {
            CGRect visible=CGRectIntersection(w.bounds,CGRectIntersection(
                [goods convertRect:goods.bounds toView:w],[list convertRect:list.bounds toView:w]));
            /* UIKit continues delivering this contact to the view hit on down.
             * The upper sibling can cover the lift point. Each scored stroke
             * still requires a fresh pan and a rising offset on the same list. */
            if (!CGRectIsEmpty(visible) && az_mall_lift_above(i,goods_at_mid,point.x,
                    midpoint.y,point.y,CGRectGetMinX(visible),CGRectGetMinY(visible),
                    CGRectGetMaxX(visible),CGRectGetMaxY(visible))) {
                within_goods=YES;
                if (!obstacles) mall_note(flags, AZ_MALL_LIFT_ABOVE);
            }
        }
        mall_note(flags, obstacles | (item ? AZ_MALL_ITEM : 0));
        if (!az_mall_route_sample(i,item,within_goods,obstacles)) {
            if (!item && !within_goods) mall_note(flags,i ? AZ_MALL_OUTSIDE_GOODS : AZ_MALL_NO_DOWN_ITEM);
            return NO;
        }
        mall_note(flags,AZ_MALL_DOWN_OK<<i);
    }
    return YES;
}

static uint32_t next_goods_path(UIWindow *w, uint32_t observe_tag, uint32_t *flags)
{
    if (observe_tag) mall_busy_detail=0;
    for (AZMallPanWitness *witness in [activeMallPans copy]) [witness finish:0];
    if (w!=mall_window || !mall_owner || !mall_count) {
        mall_note(flags, AZ_MALL_BINDING_GONE);
        return 0;
    }
    const unsigned row=mall_ray/3u, col=mall_ray%3u;
    for (unsigned n=0; n<3; ++n) {
        unsigned index=row*3u+(col+n)%3u;
        uint64_t checked=mall_now_us();
        uint32_t path=0;
        unsigned armed=0;
        for (unsigned i=0; i<mall_count; ++i) {
            if (mall_selected>=0 && (int)i!=mall_selected) continue;
            UIScrollView *list=mall_scrolls[i];
            if (!goods_path_open(w,mall_owner,list,index,flags)) continue;
            CGFloat delta=list.contentOffset.y-mall_start_y[i];
            if (!isfinite(delta) || fabs(delta)>1000000.0) {
                mall_note(flags, AZ_MALL_BAD_OFFSET);
                continue;
            }
            if (observe_tag) {
                if (mall_pan_token < 0 || mall_hit_token < 0) {
                    mall_note(flags, AZ_MALL_NO_RECEIVER);
                    continue;
                }
                UIPanGestureRecognizer *pan=list.panGestureRecognizer;
                unsigned state=(unsigned)pan.state;
                NSUInteger touches=pan.numberOfTouches;
                BOOL tracking=list.tracking, dragging=list.dragging, coasting=list.decelerating;
                BOOL previous_ended=mall_proven && mall_saved_pan && (int)i==mall_selected &&
                    (mall_states[i] & (1u << UIGestureRecognizerStateEnded));
                if (!az_mall_can_arm(state, (unsigned)MIN(touches,255u), tracking, dragging, coasting, previous_ended)) {
                    mall_busy_detail=(1u<<30) | ((observe_tag & 0xfffu)<<16) | ((i & 7u)<<13) |
                        ((unsigned)previous_ended<<12) | ((unsigned)MIN(touches,31u)<<7) | ((state & 15u)<<3) |
                        ((unsigned)coasting<<2) | ((unsigned)dragging<<1) | (unsigned)tracking;
                    mall_note(flags, AZ_MALL_PAN_BUSY);
                    continue;
                }
                armed |= 1u<<i;
            }
            if (!path) path=az_mall_path_reply(index,(int)lround(delta));
        }
        if (!path || (observe_tag && !armed)) continue;
        if (observe_tag) {
            if (notify_set_state(mall_hit_token, ((uint64_t)observe_tag << 32) | (uint32_t)checked)
                != NOTIFY_STATUS_OK) {
                mall_note(flags, AZ_MALL_NO_RECEIVER);
                return 0;
            }
            memset(mall_states,0,sizeof(mall_states));
            memset(mall_distances,0,sizeof(mall_distances));
            mall_observation=observe_tag;
            mall_proven=NO;
            mall_saved_pan=0;
            activeMallPans=[NSMutableArray array];
            for (unsigned i=0; i<mall_count; ++i) if (armed & (1u<<i))
                [activeMallPans addObject:[[AZMallPanWitness alloc] initWithSlot:i window:w tag:observe_tag]];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2*NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                if (mall_observation==observe_tag)
                    for (AZMallPanWitness *witness in [activeMallPans copy]) [witness expire];
            });
        }
        mall_ray=index;
        return path;
    }
    return 0;
}

static uint32_t find_tab(UIView *v, UIWindow *w, unsigned depth, unsigned *remaining)
{
    if (!*remaining || depth > 45 || v.hidden || v.alpha < 0.05) return 0;
    --*remaining;
    CGRect box = [v convertRect:v.bounds toView:w];
    CGPoint pt = CGPointMake(CGRectGetMidX(box), CGRectGetMidY(box));
    CGFloat x = (pt.x-CGRectGetMinX(w.bounds))/CGRectGetWidth(w.bounds);
    CGFloat y = (pt.y-CGRectGetMinY(w.bounds))/CGRectGetHeight(w.bounds);
    if (x > 0.02 && x < 0.98 && ((y >= 0.045 && y < 0.22) || (y > 0.88 && y < 0.98)) &&
        box.size.width >= 10 && box.size.width < w.bounds.size.width*0.38 &&
        box.size.height >= 8 && box.size.height < w.bounds.size.height*0.11) {
        BOOL match = mall_label(v.accessibilityLabel);
        if (!match && [v isKindOfClass:UILabel.class]) match = mall_label(((UILabel *)v).text);
        if (match) {
            UIView *hit = [w hitTest:pt withEvent:nil];
            if (hit && (hit == v || [hit isDescendantOfView:v] || [v isDescendantOfView:hit])) {
                for (UIView *item=v; item && item!=w; item=item.superview) {
                    if (item.bounds.size.width>=w.bounds.size.width*0.38 || item.bounds.size.height>=w.bounds.size.height*0.11) break;
                    if ((item.accessibilityTraits & UIAccessibilityTraitSelected) ||
                        ([item isKindOfClass:UIControl.class] && ((UIControl *)item).selected))
                        return AZ_MALL_ALREADY_HERE;
                }
                id<UICoordinateSpace> screen=w.screen.fixedCoordinateSpace;
                CGPoint p=[w convertPoint:pt toCoordinateSpace:screen];
                CGRect b=screen.bounds;
                if (!CGRectContainsPoint(b,p)) return 0;
                CGFloat sx=(p.x-CGRectGetMinX(b))/CGRectGetWidth(b), sy=(p.y-CGRectGetMinY(b))/CGRectGetHeight(b);
                return ((uint32_t)lround(sx*65535.0)<<16) | (uint32_t)lround(sy*65535.0);
            }
        }
    }
    for (UIView *child in v.subviews.reverseObjectEnumerator) {
        uint32_t found = find_tab(child,w,depth+1,remaining);
        if (found) return found;
    }
    return 0;
}

static uint32_t mall_position(UIWindow *w, unsigned mode, unsigned index, uint32_t *flags)
{
    BOOL bind=mode==1;
    if (bind) {
        mall_count=0;
        mall_selected=-1;
        mall_owner=nil;
        mall_window=nil;
    }
    if (!bind && (w!=mall_window || !mall_owner)) return 0;
    const struct az_mall_ray ray=az_mall_rays[index];
    UIView *hit=[w hitTest:ray_point(w,ray.x,ray.down) withEvent:nil];
    UIResponder *page=mall_page(hit,w);
    if (!page || (!bind && page!=mall_owner)) return 0;
    mall_note(flags, AZ_MALL_PAGE);
    UIView *endHit=bind ? [w hitTest:ray_point(w,ray.x,ray.up) withEvent:nil] : nil;
    if (bind && mall_page(endHit,w)!=page) return 0;
    mall_note(flags, AZ_MALL_BOTH_ENDS);
    for (UIView *v=hit; v && v!=w; v=v.superview) {
        if (![v isKindOfClass:UIScrollView.class]) continue;
        UIScrollView *s=(UIScrollView *)v;
        mall_note(flags, AZ_MALL_SCROLL);
        if (s.refreshControl.isRefreshing || s.contentOffset.y + s.adjustedContentInset.top < -2.0) {
            mall_note(flags, AZ_MALL_REFRESH);
            return 0;
        }
    }
    if (bind) for (UIView *v=hit; v && v!=w && mall_count<max_mall_ancestors; v=v.superview) {
        if (![v isKindOfClass:UIScrollView.class]) continue;
        UIScrollView *s=(UIScrollView *)v;
        CGRect visible=CGRectIntersection(w.bounds,[v convertRect:v.bounds toView:w]);
        if (!s.scrollEnabled || visible.size.height < w.bounds.size.height*0.35 ||
            visible.size.width < w.bounds.size.width*0.65) continue;
        mall_note(flags, AZ_MALL_VISIBLE);
        if (s.contentSize.height < s.bounds.size.height+64.0) continue;
        if (!goods_path_open(w,page,s,index,flags)) continue;
        if (!isfinite(s.contentOffset.y)) continue;
        mall_scrolls[mall_count]=s;
        mall_start_y[mall_count++]=s.contentOffset.y;
    }
    if (!mall_count) return 0;
    if (bind) { mall_window=w; mall_owner=page; mall_ray=index; }
    CGFloat best=0;
    BOOL in_tree=NO;
    for (unsigned i=0; i<mall_count; ++i) {
        if (mall_selected>=0 && (int)i!=mall_selected) continue;
        UIScrollView *s=mall_scrolls[i];
        if (!s || s.window!=w || s.hidden || !s.scrollEnabled ||
            !(hit==s || [hit isDescendantOfView:s])) continue;
        CGFloat delta=s.contentOffset.y-mall_start_y[i];
        if (!isfinite(delta) || fabs(delta)>1000000.0) continue;
        in_tree=YES;
        if (mall_selected>=0) {
            best=mode==3 ? s.contentOffset.y+s.adjustedContentInset.top : delta;
            if (!isfinite(best) || fabs(best)>1000000.0) return 0;
            break;
        }
        if (mode==3) continue;
        /* Observe content advancing in bounds before choosing a nested list.
         * A spring-loaded overscroll at the top is not a scroll witness. */
        if (!bind && delta>=AZ_MALL_MIN_ADVANCE && s.contentOffset.y>=-s.adjustedContentInset.top &&
            s.contentOffset.y<=s.contentSize.height-s.bounds.size.height+s.adjustedContentInset.bottom) {
            mall_selected=(int)i;
            best=delta;
            break;
        }
    }
    return in_tree && (mode!=3 || mall_selected>=0) ?
        (UINT32_C(0x80000000) | (uint32_t)(lround(best)+1000000L)) : 0;
}

/* Entry only. Pin the existing foreground Mall owner while the outer header
 * settles. Pick a real goods list with enough content for another fast stroke. */
static uint32_t entry_list_with_room(UIWindow *w, uint32_t tag, BOOL initial)
{
    UIResponder *page=mall_owner;
    if (!page || w!=mall_window || activeMallPans.count) return 0;
    UIScrollView *current=mall_selected>=0 ? mall_scrolls[mall_selected] : nil;
    UIScrollView *best=nil;
    CGFloat bestRoom=0;
    unsigned bestRay=0;
    unsigned headerSlot=max_mall_ancestors, headerRay=0;
    UIScrollView *innerGoods=nil;
    uint32_t result=0, headerPlan=0;
    if (initial) { mall_rebind_goods=NO; mall_header_goods=nil; }
    int fd=open("/dev/console",O_WRONLY|O_CLOEXEC|O_NOCTTY);
    unsigned reported=0;
    for (unsigned n=0; n<AZ_MALL_RAYS && !result; ++n) {
        unsigned i=(mall_ray+n)%AZ_MALL_RAYS;
        struct az_mall_ray ray=az_mall_rays[i];
        CGPoint down=ray_point(w,ray.x,ray.down), up=ray_point(w,ray.x,ray.up);
        UIView *hit=[w hitTest:down withEvent:nil];
        if (mall_page(hit,w)!=page) continue;
        UIScrollView *innerOnRay=nil;
        for (UIView *v=hit; v && v!=w; v=v.superview) {
            if (![v isKindOfClass:UIScrollView.class]) continue;
            UIScrollView *s=(UIScrollView *)v;
            CGRect visible=CGRectIntersection(w.bounds,[s convertRect:s.bounds toView:w]);
            if (CGRectIsEmpty(visible) || visible.size.height<w.bounds.size.height*0.35 ||
                visible.size.width<w.bounds.size.width*0.65 || !s.scrollEnabled) continue;
            UIEdgeInsets inset=s.adjustedContentInset;
            CGFloat content=s.contentSize.height, height=s.bounds.size.height, y=s.contentOffset.y;
            CGFloat room=content-height+inset.bottom-y;
            BOOL item=item_hit(hit,s);
            BOOL runway=az_mall_has_runway(visible.size.height,height,content,inset.top,inset.bottom,
                                           y,down.y-up.y);
            uint32_t flags=0;
            BOOL path=goods_path_open(w,page,s,i,&flags);
            if (fd>=0 && reported<8) {
                ++reported;
                dprintf(fd,"az-mall-geometry: tag=%u ray=%u item=%d visible=%.1f bounds=%.1f content=%.1f y=%.1f room=%.1f runway=%d path=%d flags=%08x\n",
                        tag,i+1,item,(double)visible.size.height,(double)height,(double)content,(double)y,
                        (double)room,runway,path,flags);
            }
            if (initial && item && runway && !innerOnRay) innerOnRay=s;
            if (initial && !current && !item && path && innerOnRay && headerSlot==max_mall_ancestors &&
                az_mall_header_leadin(room,y+inset.top,down.y-up.y)) {
                for (unsigned slot=0; slot<mall_count; ++slot) {
                    if (mall_scrolls[slot]!=s) continue;
                    headerSlot=slot;
                    headerRay=i;
                    innerGoods=innerOnRay;
                    headerPlan=az_mall_header_reply(i,room,y+inset.top,down.y-up.y);
                    break;
                }
            }
            if (!item || !runway || !path) continue;
            if (mall_rebind_goods && (s!=mall_header_goods || s.tracking || s.dragging ||
                                      s.decelerating || s.refreshControl.isRefreshing)) continue;
            if (current==s) {
                mall_ray=i;
                result=AZ_MALL_ENTRY_KEEP;
                break;
            }
            if (room>bestRoom) { best=s; bestRoom=room; bestRay=i; }
        }
    }
    if (fd>=0) close(fd);
    if (result) return result;
    if (!best) {
        if (headerSlot==max_mall_ancestors || !headerPlan || !innerGoods) return 0;
        mall_selected=(int)headerSlot;
        mall_ray=headerRay;
        mall_header_goods=innerGoods;
        mall_rebind_goods=YES;
        return headerPlan;
    }
    mall_rebind_goods=NO;
    mall_header_goods=nil;
    mall_observation=0;
    mall_proven=NO;
    mall_saved_pan=0;
    mall_count=1;
    mall_selected=0;
    mall_ray=bestRay;
    mall_scrolls[0]=best;
    mall_start_y[0]=best.contentOffset.y;
    return AZ_MALL_ENTRY_REBOUND;
}

static uint32_t mall_answer(UIWindow *w, unsigned mode, uint32_t tag, uint32_t *flags)
{
    if (mode==AZ_MALL_BUSY_DETAIL) return w==mall_window ? mall_busy_detail : 0;
    if (mode==AZ_MALL_ENTRY_RUNWAY || mode==AZ_MALL_INITIAL_RUNWAY)
        return entry_list_with_room(w,tag,mode==AZ_MALL_INITIAL_RUNWAY);
    if (mode == AZ_MALL_SAVED_PAN) {
        if (!mall_proven || !mall_owner || w != mall_window || mall_selected < 0 ||
            (unsigned)mall_selected >= mall_count || mall_scrolls[mall_selected].window != w) return 0;
        return mall_saved_pan;
    }
    if (mode>=7 && mode<=23) {
        if (w!=mall_window) return 0;
        if (mode==7) return mall_observation;
        unsigned i=(mode-8)/2;
        return (mode & 1) ? mall_distances[i] : mall_states[i];
    }
    if (mode==5 || mode==6) return next_goods_path(w, mode==6 ? tag : 0, flags);
    if (mode==1) {
        for (unsigned i=0; i<AZ_MALL_RAYS; ++i) {
            uint32_t result=mall_position(w,mode,i,flags);
            if (result) return result;
        }
        return 0;
    }
    if (mode==0) {
        /* An already-open mall can be empty while fetching its first page.
         * Tapping its active tab a second time sends it back to the top. */
        for (unsigned i=0; i<AZ_MALL_RAYS; ++i) {
            const struct az_mall_ray r=az_mall_rays[i];
            if (mall_page([w hitTest:ray_point(w,r.x,r.down) withEvent:nil],w)) return AZ_MALL_ALREADY_HERE;
        }
        unsigned budget=2200;
        return find_tab(w,w,0,&budget);
    }
    if (mode==4) return mall_window==w && mall_owner && mall_count ? mall_ray+1 : 0;
    return mall_position(w,mode,mall_ray,NULL);
}

void az_register_mall_probe(void)
{
    const char *q="com.hakios.az.mall.query", *r="com.hakios.az.mall.reply";
    int answer,token;
    if (notify_register_check(r,&answer)!=NOTIFY_STATUS_OK) return;
    if (notify_register_check(AZ_MALL_PAN_CHANNEL,&mall_pan_token)!=NOTIFY_STATUS_OK) mall_pan_token=-1;
    if (notify_register_check(AZ_MALL_HIT_CHANNEL,&mall_hit_token)!=NOTIFY_STATUS_OK) mall_hit_token=-1;
    if (notify_register_dispatch(q,&token,dispatch_get_main_queue(),^(int query){
        uint64_t request=0;
        if (notify_get_state(query,&request)!=NOTIFY_STATUS_OK || !(request>>32)) return;
        uint32_t mode=(uint32_t)request, result=0;
        BOOL trace = mode == AZ_MALL_BIND_TRACE;
        BOOL trace_path = mode == 6;
        uint32_t flags = AZ_MALL_REPLY;
        if (trace) mode = 1;
        UIApplication *app=UIApplication.sharedApplication;
        if (app.applicationState==UIApplicationStateActive &&
            (mode<=23 || mode==AZ_MALL_SAVED_PAN || mode==AZ_MALL_ENTRY_RUNWAY ||
             mode==AZ_MALL_INITIAL_RUNWAY || mode==AZ_MALL_BUSY_DETAIL)) {
            flags |= AZ_MALL_ACTIVE;
            for (UIScene *scene in app.connectedScenes) {
                if (scene.activationState!=UISceneActivationStateForegroundActive ||
                    ![scene isKindOfClass:UIWindowScene.class]) continue;
                for (UIWindow *w in ((UIWindowScene *)scene).windows) {
                    if (!w.isKeyWindow || w.hidden || w.windowLevel != UIWindowLevelNormal ||
                        w.bounds.size.width <= 0 || w.bounds.size.height <= 0 ||
                        w.windowScene.interfaceOrientation != UIInterfaceOrientationPortrait) continue;
                    flags |= AZ_MALL_WINDOW;
                    result=mall_answer(w,mode,(uint32_t)(request>>32),(trace || trace_path) ? &flags : NULL);
                    break;
                }
                if (result) break;
            }
        }
        if ((trace || trace_path) && !result) result=flags;
        notify_set_state(answer,(request & UINT64_C(0xffffffff00000000)) | result);
    })!=NOTIFY_STATUS_OK) notify_cancel(answer);
}
