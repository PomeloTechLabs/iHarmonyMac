// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Part of the arm64e Foundation registration module. NSXPCConnection
// copies a protocol reply before the service has a chance to handle it.
// Do not substitute a proxy, change its method list, or infer an argument
// type from a selector name.
static char proxy_protocol_key;

static BOOL reply_method(const char *types) {
  if (!types) return NO;
  if (*types=='V') ++types; // oneway
  return !strcmp(types,"v24@0:8@?16");
}

// Static entries are initialized before the proxy factories run. Only an
// empty selector word can change afterwards. Limit learned selectors to
// leave empty slots for the miss path. Losing a race never replaces a slot.
static void remember_reply(struct mine_sel_slot *slots, SEL sel) {
  static unsigned used;
  uintptr_t raw=selector_word(sel);
  unsigned i=selector_hash(raw);
  for (unsigned probe=0;probe<256;probe++,i=(i+1u)&255u) {
    uintptr_t seen=__atomic_load_n(&slots[i].selector,__ATOMIC_RELAXED);
    if (seen==raw) return;
    if (seen) continue;
    if (__atomic_fetch_add(&used,1,__ATOMIC_RELAXED)>=96) {
      __atomic_fetch_sub(&used,1,__ATOMIC_RELAXED);
      return;
    }
    if (__atomic_compare_exchange_n(&slots[i].selector,&seen,raw,0,
                                    __ATOMIC_RELEASE,__ATOMIC_RELAXED)) return;
    __atomic_fetch_sub(&used,1,__ATOMIC_RELAXED);
    if (seen==raw) return;
  }
}
static void learn_replies(struct mine_sel_slot *slots, Protocol *protocol, unsigned *budget) {
  if (!*budget) return;
  --*budget;
  for (int required=1;required>=0;--required) {
    unsigned n=0;
    struct objc_method_description *methods =
        protocol_copyMethodDescriptionList(protocol,required,YES,&n);
    for (unsigned i=0;i<n;i++)
      if (methods[i].name && reply_method(methods[i].types)) remember_reply(slots,methods[i].name);
    free(methods);
  }
  unsigned n=0;
  Protocol *__unsafe_unretained *parents=protocol_copyProtocolList(protocol,&n);
  for (unsigned i=0;i<n && *budget;i++) learn_replies(slots,parents[i],budget);
  free(parents);
}
id mine_xpc_create(id receiver, SEL cmd, const void *block, struct mine_sel_slot *slots) {
  Protocol *proto = nil;
  if (has_instance_class(receiver,NSXPCConnection.class))
    proto = ((NSXPCConnection *)receiver).remoteObjectInterface.protocol;
  else if (receiver)
    proto = objc_getAssociatedObject(receiver,&proxy_protocol_key);
  id proxy;
  if (cmd==@selector(remoteObjectProxy)) {
    proxy = ((id(*)(id,SEL))objc_msgSend)(receiver,cmd);
  } else {
    MinePlainNotificationContext *owner =
        (proto || has_instance_class(receiver,NSXPCConnection.class)) ? capture_plain(block) : nil;
    if (owner) {
      typedef void (^ErrHandler)(NSError *);
      ErrHandler fn = ^(NSError *error){ mine_obj_call(owner->record,error); };
      proxy = ((id(*)(id,SEL,ErrHandler))objc_msgSend)(receiver,cmd,fn);
    } else {
      proxy = ((id(*)(id,SEL,const void *))objc_msgSend)(receiver,cmd,block);
    }
  }
  // Only a proxy actually returned by a connection or one of its proxies
  // can qualify. The association follows the object, not its memory address.
  if (proto && proxy && objc_getAssociatedObject(proxy,&proxy_protocol_key)!=proto) {
    unsigned budget=32;
    learn_replies(slots,proto,&budget);
    objc_setAssociatedObject(proxy,&proxy_protocol_key,proto,OBJC_ASSOCIATION_RETAIN);
  }
  return proxy;
}

// The SDK may include a quoted Objective-C class in a Block signature.
static const char *after_object(const char *p) {
  if (*p!='@') return NULL;
  ++p;
  if (*p=='"') {
    p=strchr(p+1,'"');
    if (!p) return NULL;
    ++p;
  }
  return p;
}
enum reply_kind { unsupported, empty_reply, flag_reply, integer_reply,
                  unsigned_reply, object_reply, objects_reply, flag_error_reply };
static enum reply_kind reply_signature(const char *s) {
  if (!s) return unsupported;
  if (!strcmp(s,"v8@?0")) return empty_reply;
  if (!strcmp(s,"v12@?0B8")) return flag_reply;
  if (!strcmp(s,"v16@?0q8")) return integer_reply;
  if (!strcmp(s,"v16@?0Q8")) return unsigned_reply;
  if (!strncmp(s,"v16@?0",6)) {
    const char *p=after_object(s+6);
    if (p && !strcmp(p,"8")) return object_reply;
  } else if (!strncmp(s,"v24@?0",6)) {
    BOOL flag=s[6]=='B';
    const char *p=flag ? s+7 : after_object(s+6);
    if (p && *p=='8' && (p=after_object(p+1)) && !strcmp(p,"16"))
      return flag ? flag_error_reply : objects_reply;
  }
  return unsupported;
}
int mine_xpc_try_reply(__unsafe_unretained id receiver, SEL cmd, const void *block) {
  if (!receiver || !block) return 0;
  Protocol *proto=objc_getAssociatedObject(receiver,&proxy_protocol_key);
  if (!proto) return 0;
  struct objc_method_description method=protocol_getMethodDescription(proto,cmd,YES,YES);
  if (!method.name) method=protocol_getMethodDescription(proto,cmd,NO,YES);
  if (!method.name || !reply_method(method.types)) return 0;
  struct mine_block_info info;
  if (!mine_plain_block_info(block,&info)) return 0;
  enum reply_kind kind=reply_signature(info.signature);
  if (kind==unsupported) return 0;
  MinePlainNotificationContext *owner=capture_plain(block);
  if (!owner) return 0;
  id fn;
  switch (kind) {
    case empty_reply: { fn=^{ mine_operation_call(owner->record); }; break; }
    case flag_reply: { fn=^(BOOL b){ mine_bool_call(owner->record,b); }; break; }
    case integer_reply: { fn=^(NSInteger v){ mine_integer_call(owner->record,v); }; break; }
    case unsigned_reply: { fn=^(NSUInteger v){ mine_unsigned_call(owner->record,v); }; break; }
    case object_reply: { fn=^(id obj){ mine_obj_call(owner->record,obj); }; break; }
    case objects_reply: { fn=^(id a,id b){ mine_objects_call(owner->record,a,b); }; break; }
    case flag_error_reply: { fn=^(BOOL b,NSError *e){ mine_bool_error_call(owner->record,b,e); }; break; }
    default: return 0;
  }
  ((void(*)(id,SEL,id))objc_msgSend)(receiver,cmd,fn);
  return 1;
}
