#pragma once
#include <initializer_list>
#include <string>
#include <vector>

#include "guest.h"

namespace gta {

// Guest-visible COM objects. An object is {vtbl*, refcount, user[2]} in guest memory; its vtable is an array of
// thunks keyed "<dll>!<Iface>::<Method>" dispatching to host handlers registered with COM_METHOD.
struct ComDef {
  ComDef(const char* dll, const char* iface, std::initializer_list<const char*> methods);
  std::string dll, iface;
  std::vector<std::string> methods;
  uint32_t vtbl = 0;
};
ComDef* com_def(const std::string& iface);
uint32_t com_new(Runtime& rt, const std::string& iface, uint32_t user0 = 0, uint32_t user1 = 0);
inline uint32_t& com_user0(Runtime& rt, uint32_t self) { return rt.g.at<uint32_t>(self + 8); }
inline uint32_t& com_user1(Runtime& rt, uint32_t self) { return rt.g.at<uint32_t>(self + 12); }
// For handlers: arg(0) is `this`; method arguments start at arg(1).
// nargs counts the arguments excluding `this`.
#define COM_METHOD(dll, iface, method, nargs) \
  static ::gta::ApiReg _com_##iface##_##method(dll "!" #iface "::" #method, (nargs) + 1, [](::gta::Runtime & rt) -> uint32_t

}  // namespace gta
