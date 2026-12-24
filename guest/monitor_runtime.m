// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <Network/Network.h>
// Reuse notification capture storage. Context copies never leave their
// original ABI. Network.framework owns native Blocks and their lifetimes.
extern void *mine_notice_save(const void *);
extern void mine_notice_release(void *);
extern void mine_path_update(void *,nw_path_t);
extern void mine_path_cancel(void *);
extern void mine_connection_state(void *,nw_connection_state_t,nw_error_t);
extern void mine_connection_flag(void *,bool);
extern void mine_set_connection_path(nw_connection_t,const void *);
extern void mine_set_connection_flag(nw_connection_t,bool,const void *);
extern void mine_set_connection_state(nw_connection_t,const void *);
extern void mine_sent(void *,nw_error_t);
extern void mine_received(void *,dispatch_data_t,nw_content_context_t,bool,nw_error_t);
extern void mine_send(nw_connection_t,dispatch_data_t,nw_content_context_t,bool,const void *);
extern void mine_receive(nw_connection_t,uint32_t,uint32_t,const void *);
extern void mine_set_update(nw_path_monitor_t,const void *);
extern void mine_set_cancel(nw_path_monitor_t,const void *);
extern void mine_enumerate_interfaces(nw_path_t,const void *);
extern bool mine_visit_interface(const void *,nw_interface_t);
#if defined(MINE_PATH_REGISTER) != defined(__arm64e__)
#error Invalid path monitor ABI
#endif
#if defined(MINE_PATH_CALL)
__attribute__((used)) static const char module_id[]="Mine.Path.v4.call";
void mine_connection_flag(void *data,bool value) {
  __unsafe_unretained nw_connection_boolean_event_handler_t fn=
      (__bridge nw_connection_boolean_event_handler_t)data;
  fn(value);
}
bool mine_visit_interface(const void *data,nw_interface_t interface) {
  __unsafe_unretained nw_path_enumerate_interfaces_block_t fn=
      (__bridge nw_path_enumerate_interfaces_block_t)data;
  return fn(interface);
}
void mine_sent(void *data,nw_error_t error) {
  __unsafe_unretained nw_connection_send_completion_t fn=(__bridge nw_connection_send_completion_t)data;
  fn(error);
}
void mine_received(void *data,dispatch_data_t content,nw_content_context_t context,bool complete,nw_error_t error) {
  __unsafe_unretained nw_connection_receive_completion_t fn=(__bridge nw_connection_receive_completion_t)data;
  fn(content,context,complete,error);
}
void mine_connection_state(void *data,nw_connection_state_t state,nw_error_t error) {
  __unsafe_unretained nw_connection_state_changed_handler_t fn=
      (__bridge nw_connection_state_changed_handler_t)data;
  fn(state,error);
}
void mine_path_update(void *data,nw_path_t path) {
  __unsafe_unretained nw_path_monitor_update_handler_t fn=(__bridge nw_path_monitor_update_handler_t)data;
  fn(path);
}
void mine_path_cancel(void *data) {
  __unsafe_unretained nw_path_monitor_cancel_handler_t fn=(__bridge nw_path_monitor_cancel_handler_t)data;
  fn();
}
#elif defined(MINE_PATH_REGISTER)
#include "mac_callback_event.h"
#if defined(MINE_TRACE_CALLBACKS)
static unsigned path_flags(nw_path_t path) {
  if (!path) return 0;
  return (nw_path_get_status(path)&3) | (nw_path_has_ipv4(path)<<2) |
      (nw_path_has_ipv6(path)<<3) | (nw_path_has_dns(path)<<4) |
      (nw_path_uses_interface_type(path,nw_interface_type_wifi)<<5) |
      (nw_path_uses_interface_type(path,nw_interface_type_wired)<<6);
}
#endif
__attribute__((used)) static const char module_id[]="Mine.Path.v4.register";
// SDK NOESCAPE. Borrow the caller's block only until enumeration returns.
// The native block forwards the visitor's stop/continue decision unchanged.
void mine_enumerate_interfaces(nw_path_t path,const void *block) {
  nw_path_enumerate_interfaces(path, ^bool(nw_interface_t interface) {
    return mine_visit_interface(block,interface);
  });
}
@interface MinePathCapture : NSObject {
@public
  void *record;
  MINE_CALLBACK_FIELD
}
@end
@implementation MinePathCapture
- (void)dealloc { MINE_RELEASE(); mine_notice_release(record); }
@end
static MinePathCapture *capture(const void *block) {
  void *data=block ? mine_notice_save(block) : NULL;
  if (!data) return nil;
  MinePathCapture *owner=[MinePathCapture new];
  if (!owner) { mine_notice_release(data); return nil; }
  owner->record=data;
  return owner;
}
// All three setters accept NULL to remove an existing callback. Let the
// framework own the native block through replacement and cancellation.
void mine_set_connection_path(nw_connection_t c,const void *block) {
  MinePathCapture *owner=capture(block);
  MINE_REGISTER(owner,MineConnectionPath,block);
  if (!owner) {
    nw_connection_set_path_changed_handler(c,(__bridge nw_connection_path_event_handler_t)block);
    return;
  }
  nw_connection_set_path_changed_handler(c,^(nw_path_t path) {
    MINE_ENTER(owner,path_flags(path));
    mine_path_update(owner->record,path);
    MINE_RETURN(owner);
  });
}
void mine_set_connection_flag(nw_connection_t c,bool better,const void *block) {
  MinePathCapture *owner=capture(block);
  MINE_REGISTER(owner,better ? MineBetterPath : MineViability,block);
  nw_connection_boolean_event_handler_t fn;
  if (owner) fn=^(bool value) {
    MINE_ENTER(owner,value);
    mine_connection_flag(owner->record,value);
    MINE_RETURN(owner);
  };
  else fn=(__bridge nw_connection_boolean_event_handler_t)block;
  if (better) nw_connection_set_better_path_available_handler(c,fn);
  else nw_connection_set_viability_changed_handler(c,fn);
}
void mine_send(nw_connection_t connection,dispatch_data_t content,nw_content_context_t context,
               bool complete,const void *block) {
  MinePathCapture *owner=capture(block);
  MINE_REGISTER(owner,MineSend,block);
  if (!owner) {
    nw_connection_send(connection,content,context,complete,(__bridge nw_connection_send_completion_t)block);
    return;
  }
  nw_connection_send(connection,content,context,complete,^(nw_error_t error) {
    MINE_ENTER(owner,error!=nil);
    mine_sent(owner->record,error);
    MINE_RETURN(owner);
  });
}
void mine_receive(nw_connection_t connection,uint32_t minimum,uint32_t maximum,const void *block) {
  MinePathCapture *owner=capture(block);
  MINE_REGISTER(owner,MineReceive,block);
  if (!owner) {
    nw_connection_receive(connection,minimum,maximum,(__bridge nw_connection_receive_completion_t)block);
    return;
  }
  nw_connection_receive(connection,minimum,maximum,
      ^(dispatch_data_t content,nw_content_context_t context,bool complete,nw_error_t error) {
    MINE_ENTER(owner,(error!=nil) | (complete<<1) | ((content!=nil)<<2));
    mine_received(owner->record,content,context,complete,error);
    MINE_RETURN(owner);
  });
}
void mine_set_connection_state(nw_connection_t connection,const void *block) {
  MinePathCapture *owner=capture(block);
  MINE_REGISTER(owner,MineConnectionState,block);
  if (!owner) {
    nw_connection_set_state_changed_handler(connection,(__bridge nw_connection_state_changed_handler_t)block);
    return;
  }
  nw_connection_set_state_changed_handler(connection,^(nw_connection_state_t state,nw_error_t error) {
    MINE_ENTER(owner,(state&7) | ((error!=nil)<<3));
    mine_connection_state(owner->record,state,error);
    MINE_RETURN(owner);
  });
}
void mine_set_update(nw_path_monitor_t monitor,const void *block) {
  MinePathCapture *owner=capture(block);
  MINE_REGISTER(owner,MineMonitor,block);
  if (!owner) {
    nw_path_monitor_set_update_handler(monitor,(__bridge nw_path_monitor_update_handler_t)block);
    return;
  }
  nw_path_monitor_set_update_handler(monitor,^(nw_path_t path) {
    MINE_ENTER(owner,path_flags(path));
    mine_path_update(owner->record,path);
    MINE_RETURN(owner);
  });
}
void mine_set_cancel(nw_path_monitor_t monitor,const void *block) {
  MinePathCapture *owner=capture(block);
  MINE_REGISTER(owner,MineCancel,block);
  if (!owner) {
    nw_path_monitor_set_cancel_handler(monitor,(__bridge nw_path_monitor_cancel_handler_t)block);
    return;
  }
  nw_path_monitor_set_cancel_handler(monitor,^{
    MINE_ENTER(owner,0);
    mine_path_cancel(owner->record);
    MINE_RETURN(owner);
  });
}
#else
__attribute__((used)) static const char module_id[]="Mine.Path.v4.abi";
void nw_connection_set_path_changed_handler(nw_connection_t c,nw_connection_path_event_handler_t fn) {
  mine_set_connection_path(c,(__bridge const void *)fn);
}
void nw_connection_set_viability_changed_handler(nw_connection_t c,nw_connection_boolean_event_handler_t fn) {
  mine_set_connection_flag(c,false,(__bridge const void *)fn);
}
void nw_connection_set_better_path_available_handler(nw_connection_t c,nw_connection_boolean_event_handler_t fn) {
  mine_set_connection_flag(c,true,(__bridge const void *)fn);
}
void nw_path_enumerate_interfaces(nw_path_t path,
                                  NW_NOESCAPE nw_path_enumerate_interfaces_block_t fn) {
  mine_enumerate_interfaces(path,(__bridge const void *)fn);
}
void nw_connection_send(nw_connection_t c,dispatch_data_t content,nw_content_context_t ctx,bool complete,
                        nw_connection_send_completion_t fn) {
  mine_send(c,content,ctx,complete,(__bridge const void *)fn);
}
void nw_connection_receive(nw_connection_t c,uint32_t minimum,uint32_t maximum,
                           nw_connection_receive_completion_t fn) {
  mine_receive(c,minimum,maximum,(__bridge const void *)fn);
}
void nw_connection_set_state_changed_handler(nw_connection_t c,nw_connection_state_changed_handler_t fn) {
  mine_set_connection_state(c,(__bridge const void *)fn);
}
void nw_path_monitor_set_update_handler(nw_path_monitor_t m,nw_path_monitor_update_handler_t fn) {
  mine_set_update(m,(__bridge const void *)fn);
}
void nw_path_monitor_set_cancel_handler(nw_path_monitor_t m,nw_path_monitor_cancel_handler_t fn) {
  mine_set_cancel(m,(__bridge const void *)fn);
}
#endif
