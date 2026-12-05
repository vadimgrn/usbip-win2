/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "wdf_cpp.h"
#include "utils.h"

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
wdf::ObjectRef::ObjectRef(_In_opt_ WDFOBJECT handle, _In_ bool add_ref) :
        m_handle(handle)
{
        if (m_handle && add_ref) {
                WdfObjectReference(m_handle);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
wdf::ObjectRef::~ObjectRef()
{
        if (m_handle) {
                WdfObjectDereference(m_handle);
        }
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto wdf::ObjectRef::operator =(const ObjectRef &obj) -> ObjectRef&
{
        reset(obj.m_handle);
        return *this;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
auto wdf::ObjectRef::operator =(ObjectRef &&obj) -> ObjectRef&
{
        ObjectRef(static_cast<ObjectRef&&>(obj)).swap(*this);
        return *this;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
WDFOBJECT wdf::ObjectRef::release()
{
        auto h = m_handle;
        m_handle = WDF_NO_HANDLE;
        return h;
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void wdf::ObjectRef::reset(_In_opt_ WDFOBJECT handle, _In_ bool add_ref)
{
        if (handle == m_handle && !add_ref) [[unlikely]] {
                return;
        }

        ObjectRef(handle, add_ref).swap(*this);
}

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
void wdf::ObjectRef::swap(_Inout_ ObjectRef &r)
{
        ::swap(m_handle, r.m_handle);
}

_IRQL_requires_same_
_When_(timeout == NULL, _IRQL_requires_max_(PASSIVE_LEVEL))
_When_(timeout != NULL && *timeout == 0, _IRQL_requires_max_(DISPATCH_LEVEL))
_When_(timeout != NULL && *timeout != 0, _IRQL_requires_max_(PASSIVE_LEVEL))
_When_(timeout != NULL, _Must_inspect_result_)
NTSTATUS wdf::waitlock::acquire(_In_ WDFWAITLOCK lock, _In_opt_ LONGLONG *timeout)
{
        auto ret = m_lock ? STATUS_ALREADY_INITIALIZED : WdfWaitLockAcquire(lock, timeout); 
        if (ret == STATUS_SUCCESS) {
                static_assert(NT_SUCCESS(STATUS_TIMEOUT)); // why NT_SUCCESS(ret) is not used
                m_lock = lock;
        }
        return ret;
}
