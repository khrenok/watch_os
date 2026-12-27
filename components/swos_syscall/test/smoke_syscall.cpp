// SPDX-License-Identifier: MIT
/*
 * smoke_syscall.cpp — header self-check for the syscall component:
 * every public header compiles alone, the registry materializes,
 * dispatch runs a ping. Compiled by test/Makefile alongside the suite.
 */

#include "swos/syscall/abi.hpp"
#include "swos/syscall/table.hpp"
#include "swos/syscall/registry.hpp"
#include "swos/syscall/gate.hpp"
#include "swos/syscall/builtins.hpp"
#include "swos/syscall/client.hpp"
#include "swos/syscall/syscall.hpp"

int main()
{
    using namespace swos::syscall;
    static_assert(kSyscallCount == 13, "stage-3 table size");
    static_assert(BuiltinRegistry::size() == 13, "registry size");
    static_assert(std::is_trivially_copyable_v<Request>, "flat ABI");
    static_assert(std::is_trivially_copyable_v<Response>, "flat ABI");

    KernelCtx kctx;
    Request req{0, 41, 0, 0, 0, 0};
    Response resp{Status::Denied, 0, 0, 0, 0};
    dispatch<BuiltinRegistry>(req, resp, &kctx);
    return (resp.status == Status::Ok && resp.ret0 == 42) ? 0 : 1;
}
