#include "com.h"

#include <cstdio>
#include <cstring>

namespace gta {

static std::map<std::string, ComDef*>& defs() { static std::map<std::string, ComDef*> m; return m; }

ComDef::ComDef(const char* d, const char* i, std::initializer_list<const char*> m) : dll(d), iface(i), methods(m.begin(), m.end()) {
  defs()[iface] = this;
}
ComDef* com_def(const std::string& iface) {
  auto it = defs().find(iface);
  return it == defs().end() ? nullptr : it->second;
}

uint32_t com_new(Runtime& rt, const std::string& iface, uint32_t u0, uint32_t u1) {
  ComDef* d = com_def(iface);
  if (!d) { fprintf(stderr, "com_new: unknown interface %s\n", iface.c_str()); exit(1); }
  if (!d->vtbl) {
    d->vtbl = rt.g.heap_alloc(4 * d->methods.size());
    for (size_t i = 0; i < d->methods.size(); i++) {
      std::string key = d->iface + "::" + d->methods[i];
      uint32_t t = rt.make_thunk(d->dll, key);
      ApiDef& def = rt.thunks[t];
      if (!def.fn) {
        const std::string& m = d->methods[i];
        if (m == "AddRef") def = ApiDef{def.name, 1, [](Runtime& r) { return ++r.g.at<uint32_t>(r.arg(0) + 4); }};
        else if (m == "Release") def = ApiDef{def.name, 1, [](Runtime& r) { return r.g.at<uint32_t>(r.arg(0) + 4) ? --r.g.at<uint32_t>(r.arg(0) + 4) : 0; }};
        else if (m == "QueryInterface") def = ApiDef{def.name, 3, [](Runtime& r) {
          r.g.at<uint32_t>(r.arg(2)) = r.arg(0); r.g.at<uint32_t>(r.arg(0) + 4)++; return 0u; }};
      }
      rt.g.at<uint32_t>(d->vtbl + 4 * i) = t;
    }
  }
  uint32_t o = rt.g.heap_alloc(16);
  rt.g.at<uint32_t>(o) = d->vtbl;
  rt.g.at<uint32_t>(o + 4) = 1;
  rt.g.at<uint32_t>(o + 8) = u0;
  rt.g.at<uint32_t>(o + 12) = u1;
  return o;
}

}  // namespace gta
