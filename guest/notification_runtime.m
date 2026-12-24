// SPDX-License-Identifier: GPL-3.0-or-later
// Both ABIs use the SDK's Objective-C methods, including returned tokens,
// queues, filtering and cancellation. Own plain captures in private
// storage, presenting only compiler-generated native Blocks to system
// frameworks.
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <Block.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <stdlib.h>
#include <string.h>
#include "block_info.h"

#if !defined(MINE_NOTICE_CALL)
struct mine_sel_slot {
  uintptr_t selector;
  void *fn;
};
_Static_assert(sizeof(struct mine_sel_slot) == 16, "slot size");
static inline uintptr_t selector_word(SEL sel) {
  uintptr_t raw;
  memcpy(&raw,&sel,sizeof raw);
  return raw;
}
static inline unsigned selector_hash(uintptr_t raw) {
  return ((raw >> 4) ^ (raw >> 12)) & 255u;
}
#endif

#if defined(MINE_NOTICE_CALL)
#if defined(__arm64e__)
#error Expected a plain caller
#endif
__attribute__((used)) static const char module_id[] = "Mine.Notify.v13.call";
#include "plain_capture.h"
void *mine_notice_save(const void *data) { return mine_capture_save(data); }
void mine_notice_release(void *record) { mine_capture_release(record); }
void mine_operation_call(const void *record) {
  typedef void (^Work)(void);
  __unsafe_unretained Work fn=(__bridge Work)record;
  fn();
}
void mine_notice_call(void *record, NSNotification *note) {
  typedef void (^Handler)(NSNotification *);
  __unsafe_unretained Handler fn=(__bridge Handler)record;
  fn(note);
}
void mine_obj_call(void *record, id arg) {
  typedef void (^Handler)(id);
  __unsafe_unretained Handler fn=(__bridge Handler)record;
  fn(arg);
}
id mine_obj_ret_obj_call(void *record, id arg) {
  typedef id (^Handler)(id);
  __unsafe_unretained Handler fn=(__bridge Handler)record;
  return fn(arg);
}
void mine_bool_call(void *record, BOOL flag) {
  typedef void (^Handler)(BOOL);
  __unsafe_unretained Handler fn=(__bridge Handler)record;
  fn(flag);
}
void mine_integer_call(void *record, NSInteger value) {
  typedef void (^Handler)(NSInteger);
  __unsafe_unretained Handler fn=(__bridge Handler)record;
  fn(value);
}
void mine_unsigned_call(void *record, NSUInteger value) {
  typedef void (^Handler)(NSUInteger);
  __unsafe_unretained Handler fn=(__bridge Handler)record;
  fn(value);
}
void mine_objects_call(void *record, id first, id second) {
  typedef void (^Handler)(id, id);
  __unsafe_unretained Handler fn=(__bridge Handler)record;
  fn(first,second);
}
void mine_bool_error_call(void *record, BOOL flag, NSError *error) {
  typedef void (^Completion)(BOOL, NSError *);
  __unsafe_unretained Completion fn=(__bridge Completion)record;
  fn(flag, error);
}
BOOL mine_obj_error_ret_bool_call(void *record, id value, NSError *error) {
  typedef BOOL (^Handler)(id, NSError *);
  __unsafe_unretained Handler fn=(__bridge Handler)record;
  return fn(value, error);
}
void mine_pair_call(void *record,id value,NSError *error) {
  typedef void (^Completion)(id,NSError *);
  __unsafe_unretained Completion fn=(__bridge Completion)record;
  fn(value,error);
}
void mine_session_call(void *record, NSData *data, NSURLResponse *response, NSError *error) {
  typedef void (^Reply)(NSData *, NSURLResponse *, NSError *);
  __unsafe_unretained Reply fn=(__bridge Reply)record;
  fn(data,response,error);
}

// Synchronous enumeration/animation blocks stay on the caller's stack for the
// duration of the call. No retained copy is created.
int mine_plain_enumerator(const void *ptr) {
  const struct Capture *c=ptr;
  return c && mine_plain_callback((const void *)c->invoke,NULL);
}
BOOL mine_test_item(const void *ptr,id item,NSUInteger index,BOOL *stop) {
  typedef BOOL (^Predicate)(id,NSUInteger,BOOL *);
  __unsafe_unretained Predicate fn=(__bridge Predicate)ptr;
  return fn(item,index,stop);
}
void mine_enumerate_call(const void *ptr, id item, NSUInteger index, BOOL *stop) {
  typedef void (^Enumerator)(id, NSUInteger, BOOL *);
  __unsafe_unretained Enumerator fn=(__bridge Enumerator)ptr;
  fn(item,index,stop);
}
void mine_obj_stop_call(const void *ptr, id item, BOOL *stop) {
  typedef void (^Enumerator)(id, BOOL *);
  __unsafe_unretained Enumerator fn=(__bridge Enumerator)ptr;
  fn(item, stop);
}
void mine_key_obj_stop_call(const void *ptr, id key, id obj, BOOL *stop) {
  typedef void (^Enumerator)(id, id, BOOL *);
  __unsafe_unretained Enumerator fn=(__bridge Enumerator)ptr;
  fn(key, obj, stop);
}
void mine_attrs_range_stop_call(const void *ptr, NSDictionary *attrs, NSRange range, BOOL *stop) {
  typedef void (^Enumerator)(NSDictionary *, NSRange, BOOL *);
  __unsafe_unretained Enumerator fn=(__bridge Enumerator)ptr;
  fn(attrs, range, stop);
}
void mine_sync_obj_call(const void *ptr, id obj) {
  typedef void (^Handler)(id);
  __unsafe_unretained Handler fn=(__bridge Handler)ptr;
  fn(obj);
}

#elif defined(MINE_NOTICE_REGISTER)
#if !defined(__arm64e__)
#error Expected native registration
#endif
__attribute__((used)) static const char module_id[] = "Mine.Notify.v13.register";
extern void *mine_notice_save(const void *);
extern void mine_notice_release(void *);
extern void mine_notice_call(void *, NSNotification *);
extern void mine_obj_call(void *, id);
extern id mine_obj_ret_obj_call(void *, id);
extern void mine_bool_call(void *, BOOL);
extern void mine_integer_call(void *, NSInteger);
extern void mine_unsigned_call(void *, NSUInteger);
extern void mine_objects_call(void *, id, id);
extern void mine_bool_error_call(void *, BOOL, NSError *);
extern BOOL mine_obj_error_ret_bool_call(void *, id, NSError *);
extern void mine_operation_call(const void *);
extern void mine_session_call(void *,NSData *,NSURLResponse *,NSError *);
extern void mine_pair_call(void *,id,NSError *);
extern int mine_plain_enumerator(const void *);
extern void mine_enumerate_call(const void *, id, NSUInteger, BOOL *);
extern BOOL mine_test_item(const void *,id,NSUInteger,BOOL *);
extern void mine_obj_stop_call(const void *, id, BOOL *);
extern void mine_key_obj_stop_call(const void *, id, id, BOOL *);
extern void mine_attrs_range_stop_call(const void *, NSDictionary *, NSRange, BOOL *);
extern void mine_sync_obj_call(const void *, id);

#include "mac_callback_event.h"
@interface MinePlainNotificationContext : NSObject {
@public
  void *record;
  MINE_CALLBACK_FIELD
}
@end
@implementation MinePlainNotificationContext
- (void)dealloc { MINE_RELEASE(); mine_notice_release(record); }
@end

static BOOL has_instance_class(id receiver, Class expected) {
  if (!receiver || !expected) return NO;
  Class cls = object_getClass(receiver);
  if (class_isMetaClass(cls)) return NO;
  while (cls && cls != expected) cls = class_getSuperclass(cls);
  return cls != nil;
}
static BOOL has_class_object(id receiver, Class expected) {
  if (!receiver || !expected) return NO;
  Class cls = object_getClass(receiver);
  if (!class_isMetaClass(cls)) return NO;
  Class target = (Class)receiver;
  while (target && target != expected) target = class_getSuperclass(target);
  return target != nil;
}
static MinePlainNotificationContext *capture_plain(const void *block) {
  if (!block) return nil;
  void *saved = mine_notice_save(block);
  if (!saved) return nil;
  MinePlainNotificationContext *owner = [MinePlainNotificationContext new];
  if (!owner) { mine_notice_release(saved); return nil; }
  owner->record = saved;
  return owner;
}

// NSOperationQueue copies work before returning and may cancel it without
// invoking it. The native Block owns the plain context on both paths.
void mine_enqueue_operation(id queue, SEL cmd, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(queue, NSOperationQueue.class) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(queue,cmd,block);
    return;
  }
  [(NSOperationQueue *)queue addOperationWithBlock:^{ mine_operation_call(owner->record); }];
}
id mine_notice_register(id center, SEL cmd, NSString *name, id sender,
                        NSOperationQueue *queue, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(center, NSNotificationCenter.class) ? capture_plain(block) : nil;
  if (!owner) {
    typedef id (*Original)(id,SEL,id,id,id,const void *);
    return ((Original)objc_msgSend)(center,cmd,name,sender,queue,block);
  }
  return [(NSNotificationCenter *)center addObserverForName:name object:sender queue:queue
      usingBlock:^(NSNotification *note) { mine_notice_call(owner->record,note); }];
}
// Both data task variants have one input object and the same reply ABI.
// The session owns the native completion until success, failure or cancellation.
id mine_session_task(id session, SEL cmd, id input, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(session, NSURLSession.class) ? capture_plain(block) : nil;
  MINE_REGISTER(owner,MineSession,block);
  if (!owner) {
    typedef id (*Original)(id,SEL,id,const void *);
    return ((Original)objc_msgSend)(session,cmd,input,block);
  }
  typedef void (^Reply)(NSData *,NSURLResponse *,NSError *);
  typedef id (*Send)(id,SEL,id,Reply);
  return ((Send)objc_msgSend)(session,cmd,input,^(NSData *data,NSURLResponse *response,NSError *error){
    MINE_ENTER(owner,(error!=nil) | ((response!=nil)<<1) | ((data!=nil)<<2));
    mine_session_call(owner->record,data,response,error);
    MINE_RETURN(owner);
  });
}

// Keep the original receiver, selector, arguments and asynchronous
// result. Only the SDK-facing Block is built for the native ABI.
typedef void (^Completion)(id,NSError *);
static Completion pair_callback(id receiver,Class expected,const void *block) {
  if (!has_instance_class(receiver, expected)) return nil;
  MinePlainNotificationContext *owner = capture_plain(block);
  if (!owner) return nil;
  return ^(id value,NSError *error) { mine_pair_call(owner->record,value,error); };
}
void mine_file_completion(id receiver,SEL cmd,id url,const void *block) {
  Completion fn=pair_callback(receiver,NSFileManager.class,block);
  ((void(*)(id,SEL,id,const void *))objc_msgSend)(receiver,cmd,url,fn?(__bridge const void *)fn:block);
}
void mine_data_completion(id receiver,SEL cmd,const void *block) {
  Completion fn=pair_callback(receiver,objc_lookUpClass("DCDevice"),block);
  ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,fn?(__bridge const void *)fn:block);
}

// UserNotifications.framework (UNUserNotificationCenter)
void mine_un_request_auth(id receiver, SEL cmd, NSUInteger options, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(receiver, objc_lookUpClass("UNUserNotificationCenter")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,NSUInteger,const void *))objc_msgSend)(receiver,cmd,options,block);
    return;
  }
  typedef void (^AuthHandler)(BOOL, NSError *);
  AuthHandler fn = ^(BOOL granted, NSError *error) { mine_bool_error_call(owner->record, granted, error); };
  ((void(*)(id,SEL,NSUInteger,AuthHandler))objc_msgSend)(receiver,cmd,options,fn);
}
void mine_un_add_request(id receiver, SEL cmd, id request, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(receiver, objc_lookUpClass("UNUserNotificationCenter")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,id,const void *))objc_msgSend)(receiver,cmd,request,block);
    return;
  }
  typedef void (^ErrHandler)(NSError *);
  ErrHandler fn = ^(NSError *error) { mine_obj_call(owner->record, error); };
  ((void(*)(id,SEL,id,ErrHandler))objc_msgSend)(receiver,cmd,request,fn);
}
void mine_un_get_single(id receiver, SEL cmd, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(receiver, objc_lookUpClass("UNUserNotificationCenter")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    return;
  }
  typedef void (^ObjHandler)(id);
  ObjHandler fn = ^(id result) { mine_obj_call(owner->record, result); };
  ((void(*)(id,SEL,ObjHandler))objc_msgSend)(receiver,cmd,fn);
}

// AppKit.framework (NSEvent, NSApplication, NSWorkspace, NSWindow/NSAlert/NSSavePanel, NSAnimationContext)
id mine_event_global_monitor(id receiver, SEL cmd, unsigned long long mask, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, objc_lookUpClass("NSEvent")) ? capture_plain(block) : nil;
  if (!owner) {
    return ((id(*)(id,SEL,unsigned long long,const void *))objc_msgSend)(receiver,cmd,mask,block);
  }
  typedef void (^EventHandler)(id);
  EventHandler fn = ^(id event) { mine_obj_call(owner->record, event); };
  return ((id(*)(id,SEL,unsigned long long,EventHandler))objc_msgSend)(receiver,cmd,mask,fn);
}
id mine_event_local_monitor(id receiver, SEL cmd, unsigned long long mask, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, objc_lookUpClass("NSEvent")) ? capture_plain(block) : nil;
  if (!owner) {
    return ((id(*)(id,SEL,unsigned long long,const void *))objc_msgSend)(receiver,cmd,mask,block);
  }
  typedef id (^EventHandler)(id);
  EventHandler fn = ^id(id event) { return mine_obj_ret_obj_call(owner->record, event); };
  return ((id(*)(id,SEL,unsigned long long,EventHandler))objc_msgSend)(receiver,cmd,mask,fn);
}
// NSAppearance's drawing block is NS_NOESCAPE. AppKit installs and
// restores the drawing context, including nested calls. Do not copy a
// borrowed block or let the native slice interpret its invoke pointer.
void mine_appearance_draw(id receiver, SEL cmd, const void *block) {
  if (!has_instance_class(receiver,objc_lookUpClass("NSAppearance")) ||
      !mine_plain_enumerator(block)) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    return;
  }
  typedef void (^Draw)(void);
  Draw draw = ^{ mine_operation_call(block); };
  ((void(*)(id,SEL,Draw))objc_msgSend)(receiver,cmd,draw);
}
void mine_app_enum_windows(id receiver, SEL cmd, NSUInteger options, const void *block) {
  if (!has_instance_class(receiver, objc_lookUpClass("NSApplication")) || !mine_plain_enumerator(block)) {
    ((void(*)(id,SEL,NSUInteger,const void *))objc_msgSend)(receiver,cmd,options,block);
    return;
  }
  typedef void (^WinEnum)(id, BOOL *);
  WinEnum fn = ^(id window, BOOL *stop) { mine_obj_stop_call(block, window, stop); };
  ((void(*)(id,SEL,NSUInteger,WinEnum))objc_msgSend)(receiver,cmd,options,fn);
}
void mine_ws_open_2(id receiver, SEL cmd, id a, id b, const void *block) {
  Completion fn = pair_callback(receiver, objc_lookUpClass("NSWorkspace"), block);
  ((void(*)(id,SEL,id,id,const void *))objc_msgSend)(receiver,cmd,a,b,fn?(__bridge const void *)fn:block);
}
void mine_ws_open_3(id receiver, SEL cmd, id a, id b, id c, const void *block) {
  Completion fn = pair_callback(receiver, objc_lookUpClass("NSWorkspace"), block);
  ((void(*)(id,SEL,id,id,id,const void *))objc_msgSend)(receiver,cmd,a,b,c,fn?(__bridge const void *)fn:block);
}
void mine_sheet_completion(id receiver, SEL cmd, id win, const void *block) {
  BOOL match = has_instance_class(receiver, objc_lookUpClass("NSWindow")) ||
               has_instance_class(receiver, objc_lookUpClass("NSAlert")) ||
               has_instance_class(receiver, objc_lookUpClass("NSSavePanel"));
  MinePlainNotificationContext *owner = match ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,id,const void *))objc_msgSend)(receiver,cmd,win,block);
    return;
  }
  typedef void (^ModalHandler)(NSInteger);
  ModalHandler fn = ^(NSInteger code) { mine_integer_call(owner->record, code); };
  ((void(*)(id,SEL,id,ModalHandler))objc_msgSend)(receiver,cmd,win,fn);
}
void mine_panel_begin(id receiver, SEL cmd, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(receiver, objc_lookUpClass("NSSavePanel")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    return;
  }
  typedef void (^ModalHandler)(NSInteger);
  ModalHandler fn = ^(NSInteger code) { mine_integer_call(owner->record, code); };
  ((void(*)(id,SEL,ModalHandler))objc_msgSend)(receiver,cmd,fn);
}
void mine_anim_group(id receiver, SEL cmd, const void *changes) {
  if (!has_class_object(receiver, objc_lookUpClass("NSAnimationContext")) || !mine_plain_enumerator(changes)) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,changes);
    return;
  }
  typedef void (^AnimChanges)(id);
  AnimChanges fn = ^(id ctx) { mine_sync_obj_call(changes, ctx); };
  ((void(*)(id,SEL,AnimChanges))objc_msgSend)(receiver,cmd,fn);
}
void mine_anim_group_completion(id receiver, SEL cmd, const void *changes, const void *done) {
  if (!has_class_object(receiver, objc_lookUpClass("NSAnimationContext"))) {
    ((void(*)(id,SEL,const void *,const void *))objc_msgSend)(receiver,cmd,changes,done);
    return;
  }
  BOOL plain_changes = mine_plain_enumerator(changes);
  MinePlainNotificationContext *done_owner = capture_plain(done);
  if (!plain_changes && !done_owner) {
    ((void(*)(id,SEL,const void *,const void *))objc_msgSend)(receiver,cmd,changes,done);
    return;
  }
  typedef void (^AnimChanges)(id);
  typedef void (^AnimDone)(void);
  AnimChanges cfn = plain_changes ? ^(id ctx) { mine_sync_obj_call(changes, ctx); } : nil;
  AnimDone dfn = done_owner ? ^{ mine_operation_call(done_owner->record); } : nil;
  ((void(*)(id,SEL,const void *,const void *))objc_msgSend)(
      receiver, cmd,
      cfn ? (__bridge const void *)cfn : changes,
      dfn ? (__bridge const void *)dfn : done);
}

// Foundation.framework (NSXPCConnection, NSAttributedString, NSFileManager, NSDictionary, NSTimer)
void mine_xpc_set_void_handler(id receiver, SEL cmd, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(receiver, NSXPCConnection.class) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    return;
  }
  typedef void (^VoidHandler)(void);
  VoidHandler fn = ^{ mine_operation_call(owner->record); };
  ((void(*)(id,SEL,VoidHandler))objc_msgSend)(receiver,cmd,fn);
}
#include "xpc_reply.h"
void mine_attr_enum(id receiver, SEL cmd, NSRange range, NSUInteger opts, const void *block) {
  if (!has_instance_class(receiver, NSAttributedString.class) || !mine_plain_enumerator(block)) {
    ((void(*)(id,SEL,NSRange,NSUInteger,const void *))objc_msgSend)(receiver,cmd,range,opts,block);
    return;
  }
  typedef void (^AttrEnum)(NSDictionary *, NSRange, BOOL *);
  AttrEnum fn = ^(NSDictionary *attrs, NSRange r, BOOL *stop) { mine_attrs_range_stop_call(block, attrs, r, stop); };
  ((void(*)(id,SEL,NSRange,NSUInteger,AttrEnum))objc_msgSend)(receiver,cmd,range,opts,fn);
}
id mine_fm_enumerator(id receiver, SEL cmd, id url, id keys, NSUInteger opts, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(receiver, NSFileManager.class) ? capture_plain(block) : nil;
  if (!owner) {
    return ((id(*)(id,SEL,id,id,NSUInteger,const void *))objc_msgSend)(receiver,cmd,url,keys,opts,block);
  }
  typedef BOOL (^ErrHandler)(NSURL *, NSError *);
  ErrHandler fn = ^BOOL(NSURL *u, NSError *err) { return mine_obj_error_ret_bool_call(owner->record, u, err); };
  return ((id(*)(id,SEL,id,id,NSUInteger,ErrHandler))objc_msgSend)(receiver,cmd,url,keys,opts,fn);
}
void mine_dict_enum(id receiver, SEL cmd, const void *block) {
  if (!has_instance_class(receiver, NSDictionary.class) || !mine_plain_enumerator(block)) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    return;
  }
  [(NSDictionary *)receiver enumerateKeysAndObjectsUsingBlock:^(id key, id obj, BOOL *stop) {
    mine_key_obj_stop_call(block, key, obj, stop);
  }];
}
void mine_dict_enum_opts(id receiver, SEL cmd, NSEnumerationOptions opts, const void *block) {
  if (!has_instance_class(receiver, NSDictionary.class) || !mine_plain_enumerator(block)) {
    ((void(*)(id,SEL,NSEnumerationOptions,const void *))objc_msgSend)(receiver,cmd,opts,block);
    return;
  }
  [(NSDictionary *)receiver enumerateKeysAndObjectsWithOptions:opts usingBlock:^(id key, id obj, BOOL *stop) {
    mine_key_obj_stop_call(block, key, obj, stop);
  }];
}
id mine_timer_block(id receiver, SEL cmd, NSTimeInterval interval, BOOL repeats, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, NSTimer.class) ? capture_plain(block) : nil;
  if (!owner) {
    return ((id(*)(id,SEL,NSTimeInterval,BOOL,const void *))objc_msgSend)(receiver,cmd,interval,repeats,block);
  }
  typedef void (^TimerHandler)(NSTimer *);
  TimerHandler fn = ^(NSTimer *timer) { mine_obj_call(owner->record, timer); };
  return ((id(*)(id,SEL,NSTimeInterval,BOOL,TimerHandler))objc_msgSend)(receiver,cmd,interval,repeats,fn);
}

// AVFoundation / FileProvider / Photos / ScreenCaptureKit
void mine_av_request_access(id receiver, SEL cmd, id mediaType, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, objc_lookUpClass("AVCaptureDevice")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,id,const void *))objc_msgSend)(receiver,cmd,mediaType,block);
    return;
  }
  typedef void (^BoolHandler)(BOOL);
  BoolHandler fn = ^(BOOL granted) { mine_bool_call(owner->record, granted); };
  ((void(*)(id,SEL,id,BoolHandler))objc_msgSend)(receiver,cmd,mediaType,fn);
}
void mine_av_load_keys(id receiver, SEL cmd, id keys, const void *block) {
  BOOL match = has_instance_class(receiver, objc_lookUpClass("AVAsset")) ||
               has_instance_class(receiver, objc_lookUpClass("AVAssetTrack"));
  MinePlainNotificationContext *owner = match ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,id,const void *))objc_msgSend)(receiver,cmd,keys,block);
    return;
  }
  typedef void (^VoidHandler)(void);
  VoidHandler fn = ^{ mine_operation_call(owner->record); };
  ((void(*)(id,SEL,id,VoidHandler))objc_msgSend)(receiver,cmd,keys,fn);
}
void mine_av_finish_writing(id receiver, SEL cmd, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(receiver, objc_lookUpClass("AVAssetWriter")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    return;
  }
  typedef void (^VoidHandler)(void);
  VoidHandler fn = ^{ mine_operation_call(owner->record); };
  ((void(*)(id,SEL,VoidHandler))objc_msgSend)(receiver,cmd,fn);
}
void mine_av_request_media(id receiver, SEL cmd, id queue, const void *block) {
  MinePlainNotificationContext *owner =
      has_instance_class(receiver, objc_lookUpClass("AVAssetWriterInput")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,id,const void *))objc_msgSend)(receiver,cmd,queue,block);
    return;
  }
  typedef void (^VoidHandler)(void);
  VoidHandler fn = ^{ mine_operation_call(owner->record); };
  ((void(*)(id,SEL,id,VoidHandler))objc_msgSend)(receiver,cmd,queue,fn);
}
void mine_fp_get_domains(id receiver, SEL cmd, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, objc_lookUpClass("NSFileProviderManager")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    return;
  }
  Completion fn = ^(id domains, NSError *error) { mine_pair_call(owner->record, domains, error); };
  ((void(*)(id,SEL,Completion))objc_msgSend)(receiver,cmd,fn);
}
void mine_fp_domain_err(id receiver, SEL cmd, id domain, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, objc_lookUpClass("NSFileProviderManager")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,id,const void *))objc_msgSend)(receiver,cmd,domain,block);
    return;
  }
  typedef void (^ErrHandler)(NSError *);
  ErrHandler fn = ^(NSError *error) { mine_obj_call(owner->record, error); };
  ((void(*)(id,SEL,id,ErrHandler))objc_msgSend)(receiver,cmd,domain,fn);
}
void mine_fp_all_err(id receiver, SEL cmd, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, objc_lookUpClass("NSFileProviderManager")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    return;
  }
  typedef void (^ErrHandler)(NSError *);
  ErrHandler fn = ^(NSError *error) { mine_obj_call(owner->record, error); };
  ((void(*)(id,SEL,ErrHandler))objc_msgSend)(receiver,cmd,fn);
}
void mine_ph_request_auth(id receiver, SEL cmd, NSInteger level, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, objc_lookUpClass("PHPhotoLibrary")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,NSInteger,const void *))objc_msgSend)(receiver,cmd,level,block);
    return;
  }
  typedef void (^StatusHandler)(NSInteger);
  StatusHandler fn = ^(NSInteger status) { mine_integer_call(owner->record, status); };
  ((void(*)(id,SEL,NSInteger,StatusHandler))objc_msgSend)(receiver,cmd,level,fn);
}
void mine_ph_perform_changes(id receiver, SEL cmd, const void *changes, const void *done) {
  if (!has_instance_class(receiver, objc_lookUpClass("PHPhotoLibrary"))) {
    ((void(*)(id,SEL,const void *,const void *))objc_msgSend)(receiver,cmd,changes,done);
    return;
  }
  MinePlainNotificationContext *c_owner = capture_plain(changes);
  MinePlainNotificationContext *d_owner = capture_plain(done);
  if (!c_owner && !d_owner) {
    ((void(*)(id,SEL,const void *,const void *))objc_msgSend)(receiver,cmd,changes,done);
    return;
  }
  typedef void (^VoidHandler)(void);
  typedef void (^BoolErrHandler)(BOOL, NSError *);
  VoidHandler cfn = c_owner ? ^{ mine_operation_call(c_owner->record); } : nil;
  BoolErrHandler dfn = d_owner ? ^(BOOL ok, NSError *err) { mine_bool_error_call(d_owner->record, ok, err); } : nil;
  ((void(*)(id,SEL,const void *,const void *))objc_msgSend)(
      receiver, cmd,
      cfn ? (__bridge const void *)cfn : changes,
      dfn ? (__bridge const void *)dfn : done);
}
void mine_sc_content(id receiver, SEL cmd, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, objc_lookUpClass("SCShareableContent")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    return;
  }
  Completion fn = ^(id content, NSError *error) { mine_pair_call(owner->record, content, error); };
  ((void(*)(id,SEL,Completion))objc_msgSend)(receiver,cmd,fn);
}
void mine_sc_content_opts(id receiver, SEL cmd, BOOL excl, BOOL onScreen, const void *block) {
  MinePlainNotificationContext *owner =
      has_class_object(receiver, objc_lookUpClass("SCShareableContent")) ? capture_plain(block) : nil;
  if (!owner) {
    ((void(*)(id,SEL,BOOL,BOOL,const void *))objc_msgSend)(receiver,cmd,excl,onScreen,block);
    return;
  }
  Completion fn = ^(id content, NSError *error) { mine_pair_call(owner->record, content, error); };
  ((void(*)(id,SEL,BOOL,BOOL,Completion))objc_msgSend)(receiver,cmd,excl,onScreen,fn);
}

static BOOL plain_array(id obj, const void *block) {
  return has_instance_class(obj, NSArray.class) && mine_plain_enumerator(block);
}
// NSArray invokes predicates synchronously. Preserve its original selector,
// index range, enumeration flags and BOOL stop pointer. No retained copy.
#define TEST_BLOCK ^BOOL(id item,NSUInteger index,BOOL *stop) { return mine_test_item(block,item,index,stop); }
NSUInteger mine_first(id obj,SEL cmd,const void *block) {
  if (!plain_array(obj,block)) return ((NSUInteger(*)(id,SEL,const void *))objc_msgSend)(obj,cmd,block);
  return [(NSArray *)obj indexOfObjectPassingTest:TEST_BLOCK];
}
NSUInteger mine_first_options(id obj,SEL cmd,NSEnumerationOptions opts,const void *block) {
  if (!plain_array(obj,block)) return ((NSUInteger(*)(id,SEL,NSEnumerationOptions,const void *))objc_msgSend)(obj,cmd,opts,block);
  return [(NSArray *)obj indexOfObjectWithOptions:opts passingTest:TEST_BLOCK];
}
NSUInteger mine_first_indexes(id obj,SEL cmd,NSIndexSet *set,NSEnumerationOptions opts,const void *block) {
  if (!plain_array(obj,block)) return ((NSUInteger(*)(id,SEL,id,NSEnumerationOptions,const void *))objc_msgSend)(obj,cmd,set,opts,block);
  return [(NSArray *)obj indexOfObjectAtIndexes:set options:opts passingTest:TEST_BLOCK];
}
NSIndexSet *mine_all(id obj,SEL cmd,const void *block) {
  if (!plain_array(obj,block)) return ((id(*)(id,SEL,const void *))objc_msgSend)(obj,cmd,block);
  return [(NSArray *)obj indexesOfObjectsPassingTest:TEST_BLOCK];
}
NSIndexSet *mine_all_options(id obj,SEL cmd,NSEnumerationOptions opts,const void *block) {
  if (!plain_array(obj,block)) return ((id(*)(id,SEL,NSEnumerationOptions,const void *))objc_msgSend)(obj,cmd,opts,block);
  return [(NSArray *)obj indexesOfObjectsWithOptions:opts passingTest:TEST_BLOCK];
}
NSIndexSet *mine_all_indexes(id obj,SEL cmd,NSIndexSet *set,NSEnumerationOptions opts,const void *block) {
  if (!plain_array(obj,block)) return ((id(*)(id,SEL,id,NSEnumerationOptions,const void *))objc_msgSend)(obj,cmd,set,opts,block);
  return [(NSArray *)obj indexesOfObjectsAtIndexes:set options:opts passingTest:TEST_BLOCK];
}
#undef TEST_BLOCK
void mine_enumerate(id obj, SEL cmd, const void *block) {
  if (!plain_array(obj,block)) {
    ((void(*)(id,SEL,const void *))objc_msgSend)(obj,cmd,block);
    return;
  }
  [(NSArray *)obj enumerateObjectsUsingBlock:^(id item, NSUInteger idx, BOOL *stop) {
    mine_enumerate_call(block,item,idx,stop);
  }];
}
void mine_enumerate_options(id obj, SEL cmd, NSEnumerationOptions opts, const void *block) {
  if (!plain_array(obj,block)) {
    ((void(*)(id,SEL,NSEnumerationOptions,const void *))objc_msgSend)(obj,cmd,opts,block);
    return;
  }
  [(NSArray *)obj enumerateObjectsWithOptions:opts usingBlock:^(id item, NSUInteger idx, BOOL *stop) {
    mine_enumerate_call(block,item,idx,stop);
  }];
}
void mine_enumerate_indexes(id obj, SEL cmd, NSIndexSet *set, NSEnumerationOptions opts, const void *block) {
  if (!plain_array(obj,block)) {
    ((void(*)(id,SEL,id,NSEnumerationOptions,const void *))objc_msgSend)(obj,cmd,set,opts,block);
    return;
  }
  [(NSArray *)obj enumerateObjectsAtIndexes:set options:opts usingBlock:^(id item, NSUInteger idx, BOOL *stop) {
    mine_enumerate_call(block,item,idx,stop);
  }];
}
#else
__attribute__((used)) static const char module_id[] = "Mine.Notify.v13.abi";

// Keep ARC out of the forwarding path. In particular, copy returns +1 and
// retain of a stack Block preserves identity. A nil or tagged receiver has
// no readable class word. Forward heap Blocks and native objects unchanged.
extern void *mine_original_retain(void *);
extern void mine_original_release(void *);
extern void *original_unary(void *, SEL) __asm__("_mine_original_message");
extern void *original_zone(void *, SEL, void *) __asm__("_mine_original_message");
extern void original_void(void *, SEL) __asm__("_mine_original_message");

static __attribute__((noinline)) int valid_plain_block(void *obj) {
  struct mine_block_info info;
  return mine_plain_block_info(obj, &info);
}
static inline int plain_stack(void *obj) {
  if ((intptr_t)obj <= 0 || ((uintptr_t)obj & (sizeof(void *)-1))) return 0;
  const void *isa;
  memcpy(&isa, obj, sizeof isa);
  return isa == _NSConcreteStackBlock && valid_plain_block(obj);
}
void *mine_direct_retain(void *) __asm__("_objc_retain");
void *mine_direct_retain(void *obj) {
  if (plain_stack(obj)) return obj;
  __attribute__((musttail)) return mine_original_retain(obj);
}
void mine_direct_release(void *) __asm__("_objc_release");
void mine_direct_release(void *obj) {
  if (plain_stack(obj)) return;
  __attribute__((musttail)) return mine_original_release(obj);
}
static void *stack_retain(void *obj, SEL sel) {
  if (plain_stack(obj)) return obj;
  __attribute__((musttail)) return original_unary(obj,sel);
}
static void stack_release(void *obj, SEL sel) {
  if (plain_stack(obj)) return;
  __attribute__((musttail)) return original_void(obj,sel);
}
static void *stack_copy(void *obj, SEL sel) {
  if (plain_stack(obj)) return mine_copy_block(obj);
  __attribute__((musttail)) return original_unary(obj,sel);
}
static void *stack_copy_zone(void *obj, SEL sel, void *zone) {
  if (plain_stack(obj)) return mine_copy_block(obj);
  __attribute__((musttail)) return original_zone(obj,sel,zone);
}

extern id mine_notice_register(id, SEL, NSString *, id, NSOperationQueue *, const void *);
extern void mine_enumerate(id, SEL, const void *);
extern void mine_enumerate_options(id, SEL, NSEnumerationOptions, const void *);
extern void mine_enumerate_indexes(id, SEL, NSIndexSet *, NSEnumerationOptions, const void *);
extern void mine_file_completion(id, SEL, id, const void *);
extern void mine_data_completion(id, SEL, const void *);
extern NSUInteger mine_first(id, SEL, const void *);
extern NSUInteger mine_first_options(id, SEL, NSEnumerationOptions, const void *);
extern NSUInteger mine_first_indexes(id, SEL, NSIndexSet *, NSEnumerationOptions, const void *);
extern NSIndexSet *mine_all(id, SEL, const void *);
extern NSIndexSet *mine_all_options(id, SEL, NSEnumerationOptions, const void *);
extern NSIndexSet *mine_all_indexes(id, SEL, NSIndexSet *, NSEnumerationOptions, const void *);
extern void mine_enqueue_operation(id, SEL, const void *);
extern id mine_session_task(id, SEL, id, const void *);
extern void mine_un_request_auth(id, SEL, NSUInteger, const void *);
extern void mine_un_add_request(id, SEL, id, const void *);
extern void mine_un_get_single(id, SEL, const void *);
extern id mine_event_global_monitor(id, SEL, unsigned long long, const void *);
extern id mine_event_local_monitor(id, SEL, unsigned long long, const void *);
extern void mine_app_enum_windows(id, SEL, NSUInteger, const void *);
extern void mine_appearance_draw(id, SEL, const void *);
extern void mine_ws_open_2(id, SEL, id, id, const void *);
extern void mine_ws_open_3(id, SEL, id, id, id, const void *);
extern void mine_sheet_completion(id, SEL, id, const void *);
extern void mine_panel_begin(id, SEL, const void *);
extern void mine_anim_group(id, SEL, const void *);
extern void mine_anim_group_completion(id, SEL, const void *, const void *);
extern void mine_xpc_set_void_handler(id, SEL, const void *);
extern id mine_xpc_create(id, SEL, const void *, struct mine_sel_slot *);
extern void mine_attr_enum(id, SEL, NSRange, NSUInteger, const void *);
extern id mine_fm_enumerator(id, SEL, id, id, NSUInteger, const void *);
extern void mine_dict_enum(id, SEL, const void *);
extern void mine_dict_enum_opts(id, SEL, NSEnumerationOptions, const void *);
extern id mine_timer_block(id, SEL, NSTimeInterval, BOOL, const void *);
extern void mine_av_request_access(id, SEL, id, const void *);
extern void mine_av_load_keys(id, SEL, id, const void *);
extern void mine_av_finish_writing(id, SEL, const void *);
extern void mine_av_request_media(id, SEL, id, const void *);
extern void mine_fp_get_domains(id, SEL, const void *);
extern void mine_fp_domain_err(id, SEL, id, const void *);
extern void mine_fp_all_err(id, SEL, const void *);
extern void mine_ph_request_auth(id, SEL, NSInteger, const void *);
extern void mine_ph_perform_changes(id, SEL, const void *, const void *);
extern void mine_sc_content(id, SEL, const void *);
extern void mine_sc_content_opts(id, SEL, BOOL, BOOL, const void *);

__attribute__((visibility("hidden"))) struct mine_sel_slot mine_sel_ht[256];

static id xpc_proxy(id receiver, SEL cmd) {
  return mine_xpc_create(receiver, cmd, NULL, mine_sel_ht);
}
static id xpc_proxy_error(id receiver, SEL cmd, const void *handler) {
  return mine_xpc_create(receiver, cmd, handler, mine_sel_ht);
}

static void register_sel(const char *name, void *fn) {
  uintptr_t raw = selector_word(sel_registerName(name));
  unsigned h = selector_hash(raw);
  while (mine_sel_ht[h].selector && mine_sel_ht[h].selector != raw) h = (h + 1u) & 255u;
  mine_sel_ht[h].selector = raw;
  mine_sel_ht[h].fn = fn;
}

__attribute__((constructor)) static void init_selector(void) {
  register_sel("retain", (void *)stack_retain);
  register_sel("release", (void *)stack_release);
  register_sel("copy", (void *)stack_copy);
  register_sel("copyWithZone:", (void *)stack_copy_zone);
  register_sel("addObserverForName:object:queue:usingBlock:", (void *)mine_notice_register);
  register_sel("enumerateObjectsUsingBlock:", (void *)mine_enumerate);
  register_sel("enumerateObjectsWithOptions:usingBlock:", (void *)mine_enumerate_options);
  register_sel("enumerateObjectsAtIndexes:options:usingBlock:", (void *)mine_enumerate_indexes);
  register_sel("getFileProviderServicesForItemAtURL:completionHandler:", (void *)mine_file_completion);
  register_sel("generateTokenWithCompletionHandler:", (void *)mine_data_completion);
  register_sel("indexOfObjectPassingTest:", (void *)mine_first);
  register_sel("indexOfObjectWithOptions:passingTest:", (void *)mine_first_options);
  register_sel("indexOfObjectAtIndexes:options:passingTest:", (void *)mine_first_indexes);
  register_sel("indexesOfObjectsPassingTest:", (void *)mine_all);
  register_sel("indexesOfObjectsWithOptions:passingTest:", (void *)mine_all_options);
  register_sel("indexesOfObjectsAtIndexes:options:passingTest:", (void *)mine_all_indexes);
  register_sel("addOperationWithBlock:", (void *)mine_enqueue_operation);
  register_sel("dataTaskWithRequest:completionHandler:", (void *)mine_session_task);
  register_sel("dataTaskWithURL:completionHandler:", (void *)mine_session_task);
  register_sel("requestAuthorizationWithOptions:completionHandler:", (void *)mine_un_request_auth);
  register_sel("addNotificationRequest:withCompletionHandler:", (void *)mine_un_add_request);
  register_sel("getDeliveredNotificationsWithCompletionHandler:", (void *)mine_un_get_single);
  register_sel("getPendingNotificationRequestsWithCompletionHandler:", (void *)mine_un_get_single);
  register_sel("getNotificationSettingsWithCompletionHandler:", (void *)mine_un_get_single);
  register_sel("getNotificationCategoriesWithCompletionHandler:", (void *)mine_un_get_single);
  register_sel("addGlobalMonitorForEventsMatchingMask:handler:", (void *)mine_event_global_monitor);
  register_sel("addLocalMonitorForEventsMatchingMask:handler:", (void *)mine_event_local_monitor);
  register_sel("enumerateWindowsWithOptions:usingBlock:", (void *)mine_app_enum_windows);
  register_sel("performAsCurrentDrawingAppearance:", (void *)mine_appearance_draw);
  register_sel("openApplicationAtURL:configuration:completionHandler:", (void *)mine_ws_open_2);
  register_sel("openURL:configuration:completionHandler:", (void *)mine_ws_open_2);
  register_sel("openURLs:withApplicationAtURL:configuration:completionHandler:", (void *)mine_ws_open_3);
  register_sel("beginSheet:completionHandler:", (void *)mine_sheet_completion);
  register_sel("beginCriticalSheet:completionHandler:", (void *)mine_sheet_completion);
  register_sel("beginSheetModalForWindow:completionHandler:", (void *)mine_sheet_completion);
  register_sel("beginWithCompletionHandler:", (void *)mine_panel_begin);
  register_sel("runAnimationGroup:", (void *)mine_anim_group);
  register_sel("runAnimationGroup:completionHandler:", (void *)mine_anim_group_completion);
  register_sel("setInterruptionHandler:", (void *)mine_xpc_set_void_handler);
  register_sel("setInvalidationHandler:", (void *)mine_xpc_set_void_handler);
  register_sel("remoteObjectProxy", (void *)xpc_proxy);
  register_sel("remoteObjectProxyWithErrorHandler:", (void *)xpc_proxy_error);
  register_sel("synchronousRemoteObjectProxyWithErrorHandler:", (void *)xpc_proxy_error);
  register_sel("enumerateAttributesInRange:options:usingBlock:", (void *)mine_attr_enum);
  register_sel("enumeratorAtURL:includingPropertiesForKeys:options:errorHandler:", (void *)mine_fm_enumerator);
  register_sel("enumerateKeysAndObjectsUsingBlock:", (void *)mine_dict_enum);
  register_sel("enumerateKeysAndObjectsWithOptions:usingBlock:", (void *)mine_dict_enum_opts);
  register_sel("scheduledTimerWithTimeInterval:repeats:block:", (void *)mine_timer_block);
  register_sel("timerWithTimeInterval:repeats:block:", (void *)mine_timer_block);
  register_sel("requestAccessForMediaType:completionHandler:", (void *)mine_av_request_access);
  register_sel("loadValuesAsynchronouslyForKeys:completionHandler:", (void *)mine_av_load_keys);
  register_sel("finishWritingWithCompletionHandler:", (void *)mine_av_finish_writing);
  register_sel("requestMediaDataWhenReadyOnQueue:usingBlock:", (void *)mine_av_request_media);
  register_sel("getDomainsWithCompletionHandler:", (void *)mine_fp_get_domains);
  register_sel("addDomain:completionHandler:", (void *)mine_fp_domain_err);
  register_sel("removeDomain:completionHandler:", (void *)mine_fp_domain_err);
  register_sel("removeAllDomainsWithCompletionHandler:", (void *)mine_fp_all_err);
  register_sel("requestAuthorizationForAccessLevel:handler:", (void *)mine_ph_request_auth);
  register_sel("performChanges:completionHandler:", (void *)mine_ph_perform_changes);
  register_sel("getShareableContentWithCompletionHandler:", (void *)mine_sc_content);
  register_sel("getShareableContentExcludingDesktopWindows:onScreenWindowsOnly:completionHandler:", (void *)mine_sc_content_opts);
}
#endif
