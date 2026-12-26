/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include <ntddk.h>
#include "wsk_cpp.h"
#include "irp.h"
#include "rundown.h"

#include <ntstrsafe.h>

namespace
{

using libdrv::sync_irp;
const ULONG WSK_POOL_TAG = 'KSWV';

const WSK_CLIENT_DISPATCH g_Dispatch{ MAKE_WSK_VERSION(1, 0) };
WSK_REGISTRATION g_Registration;

enum { F_REGISTER, F_CAPTURE };
LONG g_init_flags;

RTL_RUN_ONCE g_npi_once = RTL_RUN_ONCE_INIT;
WSK_PROVIDER_NPI g_npi_prov;

_Function_class_(RTL_RUN_ONCE_INIT_FN)
_When_(Parameter, _IRQL_requires_(PASSIVE_LEVEL))
_When_(!Parameter, _IRQL_requires_max_(APC_LEVEL))
_IRQL_requires_same_
PAGED ULONG NTAPI ProviderNpiInit(
        _Inout_ PRTL_RUN_ONCE, _Inout_opt_ PVOID Parameter, [[maybe_unused]] _Inout_opt_ PVOID* Context)
{
        PAGED_CODE();
        NT_ASSERT(!Context);

        auto prov = static_cast<WSK_PROVIDER_NPI*>(Parameter);
        if (!(prov && BitTest(&g_init_flags, F_REGISTER))) {
                return false;
        }

        enum { TIMEOUT = 5*60*1000 }; // milliseconds, @see WSK_INFINITE_WAIT

        static_assert(NT_SUCCESS(STATUS_TIMEOUT)); // why NT_SUCCESS is not used
        auto ok = WskCaptureProviderNPI(&g_Registration, TIMEOUT, prov) == STATUS_SUCCESS;
        if (ok) {
                InterlockedBitTestAndSet(&g_init_flags, F_CAPTURE);
        }

        return ok;
}

/*
 * Must not be called after ReleaseProviderNPI.
 */
_IRQL_requires_same_
_When_(!testonly, _IRQL_requires_(PASSIVE_LEVEL))
_When_(testonly, _IRQL_requires_max_(APC_LEVEL))
PAGED auto GetProviderNPI(bool testonly = false)
{
        PAGED_CODE();

        auto st = RtlRunOnceExecuteOnce(&g_npi_once, ProviderNpiInit, testonly ? nullptr : &g_npi_prov, nullptr);
        return NT_SUCCESS(st) ? &g_npi_prov : nullptr;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED void ReleaseProviderNPI()
{
        PAGED_CODE();

        if (GetProviderNPI(true); InterlockedBitTestAndReset(&g_init_flags, F_CAPTURE)) {
                WskReleaseProviderNPI(&g_Registration);
                RtlRunOnceInitialize(&g_npi_once);
        }
}

} // namespace


struct wsk::SOCKET
{
        WSK_SOCKET *Self{};

        sync_irp recv_irp{ libdrv::defer_init }; // recv/send can be called concurrently
        sync_irp send_irp{ libdrv::defer_init };
        sync_irp close_irp{ libdrv::defer_init }; // exclusively for wsk::close

        union { // shortcuts to Self->Dispatch
                const WSK_PROVIDER_BASIC_DISPATCH *Basic{};
                const WSK_PROVIDER_LISTEN_DISPATCH *Listen;
                const WSK_PROVIDER_DATAGRAM_DISPATCH *Datagram;
                const WSK_PROVIDER_CONNECTION_DISPATCH *Connection;
                const WSK_PROVIDER_STREAM_DISPATCH *Stream;
        };

        EX_RUNDOWN_REF rundown{};
        KEVENT close_done{};
        LONG is_closed{};

        static void* operator new(size_t, void *ptr) noexcept { return ptr; }
        static void operator delete(void*, void*) noexcept {}
        static void operator delete(void *ptr, size_t) noexcept { ExFreePoolWithTag(ptr, WSK_POOL_TAG); }

        template<typename F, typename... Args>
        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        NTSTATUS invoke(_Out_opt_ bool *submitted, F &&f, Args&&... args)
        {
                libdrv::rundown_guard guard(rundown);
                if (submitted) {
                        *submitted = guard.is_acquired();
                }

                if (!guard.is_acquired()) [[unlikely]] {
                        return STATUS_NOT_SUPPORTED;
                }

                return f(static_cast<Args&&>(args)...);
        }

        template<typename F, typename... Args>
        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        auto invoke(F &&f, Args&&... args)
        {
                return invoke(static_cast<bool*>(nullptr), static_cast<F&&>(f), static_cast<Args&&>(args)...);
        }
};


namespace
{

using namespace wsk;

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto alloc_socket(_Out_ SOCKET* &sock)
{
        auto raw = ExAllocatePoolZero(NonPagedPoolNx, sizeof(*sock), WSK_POOL_TAG);
        if (!raw) {
                sock = nullptr;
                return STATUS_INSUFFICIENT_RESOURCES;
        }
        sock = new(raw) SOCKET; // placement new

        ExInitializeRundownProtection(&sock->rundown);
        KeInitializeEvent(&sock->close_done, NotificationEvent, false);

        sync_irp* v[] = {
                &sock->recv_irp,
                &sock->send_irp,
                &sock->close_irp,
        };

        for (auto irp: v) {
                auto st = irp->ctor();
                if (!NT_SUCCESS(st)) {
                        free(sock);
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED auto setsockopt(_In_ SOCKET *sock, int level, int optname, void *optval, size_t optsize)
{
        PAGED_CODE();
        return control(sock, WskSetOption, optname, level, optsize, optval, 0, nullptr, nullptr, true, nullptr);
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED auto getsockopt(_In_ SOCKET *sock, int level, int optname, void *optval, size_t optsize)
{
        PAGED_CODE();

        SIZE_T actual = 0;
        auto st = control(sock, WskGetOption, optname, level, 0, nullptr, optsize, optval, nullptr, true, &actual);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        return actual == optsize ?  STATUS_SUCCESS : STATUS_INVALID_BUFFER_SIZE;

}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED auto transfer(
        _In_ SOCKET *sock, _In_ WSK_BUF *buffer, _In_ ULONG flags, _Out_ SIZE_T &actual,
        _In_ bool send, _In_ const wait_options &opt)
{
        PAGED_CODE();
        NT_ASSERT(sock);

        sync_irp *irp;
        PFN_WSK_SEND func; // the same as PFN_WSK_RECEIVE

        if (auto con = sock->Connection; send) {
                irp = &sock->send_irp;
                func = con->WskSend;
        } else {
                irp = &sock->recv_irp;
                func = con->WskReceive;
        }

        irp->reset();

        auto st = sock->invoke(func, sock->Self, buffer, flags, irp->get());
        irp->wait_for_completion(st, opt.abort_cnt, opt.abort_events, opt.timeout);

        actual = NT_SUCCESS(st) ? (*irp)->IoStatus.Information : 0;
        return st;
}

} // namespace


_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS wsk::send(
        _In_ SOCKET *sock, _In_ WSK_BUF *buffer, _In_ ULONG flags, _In_ IRP *irp, _Out_opt_ bool *submitted)
{
        NT_ASSERT(sock);
        return sock->invoke(submitted, sock->Connection->WskSend, sock->Self, buffer, flags, irp);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS wsk::receive(
        _In_ SOCKET *sock, _In_ WSK_BUF *buffer, _In_ ULONG flags, _In_ IRP *irp, _Out_opt_ bool *submitted)
{
        NT_ASSERT(sock);
        return sock->invoke(submitted, sock->Connection->WskReceive, sock->Self, buffer, flags, irp);
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::send(_In_ SOCKET *sock, _In_ WSK_BUF *buffer, _In_ ULONG flags, _In_ const wait_options &opt)
{
        PAGED_CODE();

        SIZE_T sent = 0;
        auto st = transfer(sock, buffer, flags, sent, true, opt);

        if (NT_SUCCESS(st) && sent != buffer->Length) {
                st = STATUS_PARTIAL_COPY;
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::receive(
        _In_ SOCKET *sock, _In_ WSK_BUF *buffer, _In_ ULONG flags, _Out_opt_ SIZE_T *actual,
        _In_ const wait_options &opt)
{
        PAGED_CODE();

        if (!actual) {
                flags |= WSK_FLAG_WAITALL;
        }

        SIZE_T received = 0;
        auto st = transfer(sock, buffer, flags, received, false, opt);

        if (actual) {
                *actual = received;
        } else if (NT_SUCCESS(st) && received != buffer->Length) {
                static_assert(!NT_SUCCESS(STATUS_PARTIAL_COPY));
                static_assert(!NT_SUCCESS(STATUS_CONNECTION_DISCONNECTED));
                st = received ? STATUS_PARTIAL_COPY : STATUS_CONNECTION_DISCONNECTED;
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS wsk::getaddrinfo(
        _Out_ ADDRINFOEXW* &Result,
        _In_opt_ UNICODE_STRING *NodeName,
        _In_opt_ UNICODE_STRING *ServiceName,
        _In_opt_ ADDRINFOEXW *Hints,
        _Inout_ IRP *irp,
        _Out_opt_ bool *submitted)
{
        PAGED_CODE();
        Result = nullptr;

        if (submitted) {
                *submitted = false;
        }

        auto prov = GetProviderNPI();
        if (!prov) {
                return STATUS_UNSUCCESSFUL;
        }

        if (submitted) {
                *submitted = true;
        }

        return prov->Dispatch->WskGetAddressInfo(prov->Client, NodeName, ServiceName,
                                                0, // NameSpace
                                                nullptr, // Provider
                                                Hints,
                                                &Result,
                                                nullptr, // OwningProcess
                                                nullptr, // OwningThread
                                                irp);
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void wsk::free(_In_opt_ ADDRINFOEXW *AddrInfo)
{
        PAGED_CODE();

        if (!AddrInfo) {
                //
        } else if (auto prov = GetProviderNPI(true)) {
                prov->Dispatch->WskFreeAddressInfo(prov->Client, AddrInfo);
        } else {
                NT_ASSERT(!"GetProviderNPI");
        }
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS wsk::socket(
        _Out_ SOCKET* &sock,
        _In_ ADDRESS_FAMILY AddressFamily,
        _In_ USHORT SocketType,
        _In_ ULONG Protocol,
        _In_ ULONG Flags,
        _In_opt_ void *SocketContext,
        _In_opt_ const void *Dispatch)
{
        PAGED_CODE();
        sock = nullptr;

        auto prov = GetProviderNPI();
        if (!prov) {
                return STATUS_UNSUCCESSFUL;
        }

        auto st = alloc_socket(sock);
        if (!NT_SUCCESS(st)) {
                return st;
        }

        sync_irp irp;
        if (!irp) {
                free(sock);
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        st = prov->Dispatch->WskSocket(prov->Client, AddressFamily, SocketType, Protocol, Flags, SocketContext, Dispatch,
                                        nullptr, // OwningProcess
                                        nullptr, // OwningThread
                                        nullptr, // SecurityDescriptor
                                        irp.get());

        irp.wait_for_completion(st);

        if (NT_SUCCESS(st)) {
                sock->Self = reinterpret_cast<WSK_SOCKET*>(irp->IoStatus.Information);
                sock->Basic = static_cast<decltype(sock->Basic)>(sock->Self->Dispatch);
        } else {
                free(sock);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS wsk::control_client(
        _In_ ULONG ControlCode,
        _In_ SIZE_T InputSize,
        _In_reads_bytes_opt_(InputSize) void *InputBuffer,
        _In_ SIZE_T OutputSize,
        _Out_writes_bytes_opt_(OutputSize) void *OutputBuffer,
        _Out_opt_ SIZE_T *OutputSizeReturned,
        _In_ bool use_irp)
{
        PAGED_CODE();

        if (use_irp && OutputBuffer && !OutputSizeReturned) {
                return STATUS_INVALID_PARAMETER;
        }

        auto prov = GetProviderNPI();
        if (!prov) {
                return STATUS_UNSUCCESSFUL;
        }

        auto WskControlClient = prov->Dispatch->WskControlClient;

        if (!use_irp) {
                return WskControlClient(prov->Client, ControlCode, InputSize, InputBuffer,
                                        OutputSize, OutputBuffer, OutputSizeReturned, nullptr);
        }

        sync_irp irp;
        if (!irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        auto st = WskControlClient(prov->Client, ControlCode, InputSize, InputBuffer,
                                   OutputSize, OutputBuffer, nullptr, irp.get());

        irp.wait_for_completion(st);

        if ((NT_SUCCESS(st) || st == STATUS_BUFFER_OVERFLOW) && OutputSizeReturned) {
                static_assert(!NT_SUCCESS(STATUS_BUFFER_OVERFLOW));
                *OutputSizeReturned = irp->IoStatus.Information;
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::control(
        _In_ SOCKET *sock,
        _In_ WSK_CONTROL_SOCKET_TYPE RequestType,
        _In_ ULONG ControlCode,
        _In_ ULONG Level,
        _In_ SIZE_T InputSize,
        _In_reads_bytes_opt_(InputSize) PVOID InputBuffer,
        _In_ SIZE_T OutputSize,
        _Out_writes_bytes_opt_(OutputSize) PVOID OutputBuffer,
        _Out_opt_ SIZE_T *OutputSizeReturned,
        _In_ bool use_irp,
        _Out_opt_ SIZE_T *OutputSizeReturnedIrp)
{
        PAGED_CODE();
        NT_ASSERT(sock);

        if (OutputSizeReturnedIrp) {
                *OutputSizeReturnedIrp = 0;
        }

        if (!use_irp) {
                return sock->invoke(sock->Basic->WskControlSocket,
                                    sock->Self, RequestType, ControlCode, Level,
                                    InputSize, InputBuffer,
                                    OutputSize, OutputBuffer, OutputSizeReturned, nullptr);
        }

        if (OutputSizeReturned) {
                return STATUS_INVALID_PARAMETER;
        }

        sync_irp irp;
        if (!irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        auto st = sock->invoke(sock->Basic->WskControlSocket,
                               sock->Self, RequestType, ControlCode, Level,
                               InputSize, InputBuffer,
                               OutputSize, OutputBuffer, nullptr, irp.get());

        irp.wait_for_completion(st);

        if ((NT_SUCCESS(st) || st == STATUS_BUFFER_OVERFLOW) && OutputSizeReturnedIrp) {
                static_assert(!NT_SUCCESS(STATUS_BUFFER_OVERFLOW));
                *OutputSizeReturnedIrp = irp->IoStatus.Information;
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::event_callback_control(_In_ SOCKET *sock, _In_ ULONG EventMask, _In_ bool wait4disable)
{
        PAGED_CODE();

        if (wait4disable && !(EventMask & WSK_EVENT_DISABLE)) {
                return STATUS_INVALID_PARAMETER;
        }

        WSK_EVENT_CALLBACK_CONTROL r {
                .NpiId = &NPI_WSK_INTERFACE_ID,
                .EventMask = EventMask
        };

        return control(sock, WskSetOption, SO_WSK_EVENT_CALLBACK, SOL_SOCKET,
                       sizeof(r), &r, 0, nullptr, nullptr, wait4disable, nullptr);
}

/*
 * Before calling the WskCloseSocket function, a WSK application must ensure that there are no other
 * function calls in progress to any of the socket's functions, including any extension functions,
 * in any of the application's other threads.
 *
 * After ExWaitForRundownProtectionRelease returns, the shared object is in a run-down state.
 * If the driver is to delete the object, the driver typically calls the ExFreePool routine
 * to free the memory that was allocated for the object. ExRundownCompleted is strictly required
 * only if you plan to reinitialize and reuse EX_RUNDOWN_REF via ExReInitializeRundownProtection.
 *
 * Cache-aware run-down protection is not used. At peak load, at most two threads (1 sender + 1 receiver)
 * ever touch sock->rundown concurrently for a given device. Two threads do not cause cache line bouncing
 * or CPU stall cycles.
 *
 * After this call, further calls must return STATUS_NOT_SUPPORTED.
 * @see SOCKET::invoke
 */
_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::close(_In_ SOCKET *sock)
{
        PAGED_CODE();

        if (!sock) {
                return STATUS_INVALID_PARAMETER;
        }

        if (InterlockedExchange(&sock->is_closed, true)) {
                NT_VERIFY(KeWaitForSingleObject(&sock->close_done, Executive, KernelMode, false, nullptr) == STATUS_SUCCESS);
                return STATUS_NOT_SUPPORTED;
        }

        ExWaitForRundownProtectionRelease(&sock->rundown); // ExRundownCompleted is not required

        auto &irp = sock->close_irp;
        irp.reset();

        auto st = sock->Basic->WskCloseSocket(sock->Self, irp.get());
        irp.wait_for_completion(st);

        KeSetEvent(&sock->close_done, IO_NO_INCREMENT, false);
        return st;
}

/*
 * @param sock must be closed
 */
_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void wsk::free(_Inout_ SOCKET* &sock)
{
        if (auto &s = sock) {
                delete s;
                s = nullptr;
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::bind(_In_ SOCKET *sock, _In_ SOCKADDR *LocalAddress)
{
        PAGED_CODE();
        NT_ASSERT(sock);

        sync_irp irp;
        if (!irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        auto st = sock->invoke(sock->Connection->WskBind, sock->Self, LocalAddress, 0, irp.get());
        return irp.wait_for_completion(st);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS wsk::connect(_In_ SOCKET *sock, _In_ SOCKADDR *RemoteAddress, _In_ IRP *irp, _Out_opt_ bool *submitted)
{
        NT_ASSERT(sock);
        return sock->invoke(submitted, sock->Connection->WskConnect, sock->Self, RemoteAddress, 0, irp);
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::disconnect(_In_ SOCKET *sock, _In_opt_ WSK_BUF *buffer, _In_ ULONG flags)
{
        PAGED_CODE();
        NT_ASSERT(sock);

        sync_irp irp;
        if (!irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        auto st = sock->invoke(sock->Connection->WskDisconnect, sock->Self, buffer, flags, irp.get());
        return irp.wait_for_completion(st);
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::getlocaladdr(_In_ SOCKET *sock, _Out_ SOCKADDR *LocalAddress)
{
        PAGED_CODE();
        NT_ASSERT(sock);

        sync_irp irp;
        if (!irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        auto st = sock->invoke(sock->Connection->WskGetLocalAddress, sock->Self, LocalAddress, irp.get());
        return irp.wait_for_completion(st);
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::getremoteaddr(_In_ SOCKET *sock, _Out_ SOCKADDR *RemoteAddress)
{
        PAGED_CODE();
        NT_ASSERT(sock);

        sync_irp irp;
        if (!irp) {
                return STATUS_INSUFFICIENT_RESOURCES;
        }

        auto st = sock->invoke(sock->Connection->WskGetRemoteAddress, sock->Self, RemoteAddress, irp.get());
        return irp.wait_for_completion(st);
}

/*
 * Error if optval is ULONG, one byte is written actually.
 */
_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::get_keepalive(_In_ SOCKET *sock, _Out_ bool &optval)
{
        PAGED_CODE();
        return getsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &optval, sizeof(optval));
}

/*
 * TCP_NODELAY is not supported, see WSK_FLAG_NODELAY.
 * TCP_KEEPIDLE default is 2*60*60 sec.
 */
_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::set_keepalive(_In_ SOCKET *sock, _In_ int idle, _In_ int cnt, _In_ int intvl)
{
        PAGED_CODE();

        bool optval = true; // ULONG is OK too
        auto st = setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &optval, sizeof(optval));
        if (!NT_SUCCESS(st)) {
                return st;
        }

        static_assert(sizeof(idle) == sizeof(ULONG));

        if (idle > 0) {
                st = setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)); // seconds
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        if (cnt > 0) {
                st = setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        if (intvl > 0) {
                st = setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl)); // seconds
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_max_(APC_LEVEL)
PAGED NTSTATUS wsk::get_keepalive_opts(_In_ SOCKET *sock, _Out_opt_ int *idle, _Out_opt_ int *cnt, _Out_opt_ int *intvl)
{
        PAGED_CODE();

        if (idle) {
                auto st = getsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, idle, sizeof(*idle));
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        if (cnt) {
                auto st = getsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, cnt, sizeof(*cnt));
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        if (intvl) {
                auto st = getsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, intvl, sizeof(*intvl));
                if (!NT_SUCCESS(st)) {
                        return st;
                }
        }

        return STATUS_SUCCESS;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED NTSTATUS wsk::initialize()
{
        PAGED_CODE();
        WSK_CLIENT_NPI npi { .Dispatch = &g_Dispatch };

        auto st = WskRegister(&npi, &g_Registration);
        if (NT_SUCCESS(st)) {
                InterlockedBitTestAndSet(&g_init_flags, F_REGISTER);
        }

        return st;
}

_IRQL_requires_same_
_IRQL_requires_(PASSIVE_LEVEL)
PAGED void wsk::shutdown()
{
        PAGED_CODE();
        ReleaseProviderNPI();

        if (InterlockedBitTestAndReset(&g_init_flags, F_REGISTER)) {
                WskDeregister(&g_Registration);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
const char* wsk::ReceiveEventFlags(_Out_writes_bytes_(len) char *buf, _In_ size_t len, _In_ ULONG Flags)
{
        auto st = RtlStringCbPrintfA(buf, len, "%s%s%s",
                                        Flags & WSK_FLAG_RELEASE_ASAP ? ":RELEASE_ASAP" : "",
                                        Flags & WSK_FLAG_ENTIRE_MESSAGE ? ":ENTIRE_MESSAGE" : "",
                                        Flags & WSK_FLAG_AT_DISPATCH_LEVEL ? ":AT_DISPATCH_LEVEL" : "");

        return st != STATUS_INVALID_PARAMETER ? buf : "ReceiveEventFlags invalid parameter";
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
const char* wsk::DisconnectEventFlags(_Out_writes_bytes_(len) char *buf, _In_ size_t len, _In_ ULONG Flags)
{
        auto st = RtlStringCbPrintfA(buf, len, "%s%s",
                Flags & WSK_FLAG_ABORTIVE ? ":ABORTIVE" : "",
                Flags & WSK_FLAG_AT_DISPATCH_LEVEL ? ":AT_DISPATCH_LEVEL" : "");

        return st != STATUS_INVALID_PARAMETER ? buf : "DisconnectEventFlags invalid parameter";
}
