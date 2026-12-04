#include "acl_provider.h"

namespace linas {

namespace {
IAclProvider* g_provider = nullptr;
}

void SetAclProvider(IAclProvider* provider) {
    g_provider = provider;
}

IAclProvider* GetAclProvider() {
    return g_provider;
}

} // namespace linas
