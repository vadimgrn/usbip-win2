/*
 * Copyright (c) 2025-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <wdm.h>

namespace wdm
{

class object_reference
{
public:
        constexpr object_reference() = default;

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        explicit object_reference(_In_opt_ void *obj, _In_ bool add_ref = true) :
                object_reference(obj, false, add_ref) {}

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        explicit object_reference(_In_opt_ void *obj, _In_ bool defer_delete, _In_ bool add_ref);

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        ~object_reference();

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        object_reference(_In_ const object_reference &other) :
                object_reference(other.m_obj, other.m_defer_delete, true) {}

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        object_reference& operator =(_In_ const object_reference &other);

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        object_reference(_Inout_ object_reference&& other);

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        object_reference& operator =(_Inout_ object_reference&& other);

        constexpr explicit operator bool() const { return m_obj; }
        constexpr bool operator !() const { return !m_obj; }

        constexpr bool operator ==(decltype(nullptr)) const { return m_obj == nullptr; }

        friend constexpr bool operator ==(_In_ const object_reference &a, _In_ const object_reference &b) {
                return a.m_obj == b.m_obj;
        }

        template<typename T = void>
        constexpr auto get(this auto&& self) { return static_cast<T*>(self.m_obj); }

        constexpr void set_defer_delete() { m_defer_delete = true; }
        constexpr auto get_defer_delete() const { return m_defer_delete; }

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        void reset(_In_opt_ void *obj = nullptr, _In_ bool add_ref = true) { reset(obj, false, add_ref); }

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        void reset(_In_opt_ void *obj, _In_ bool defer_delete, _In_ bool add_ref);

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        void *release();

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        void swap(_Inout_ object_reference &other);

private:
        void *m_obj{};
        bool m_defer_delete{};
};

_IRQL_requires_same_
_IRQL_requires_max_(DISPATCH_LEVEL)
inline void swap(_Inout_ object_reference &a, _Inout_ object_reference &b)
{
        a.swap(b);
}

template<typename T>
class object_ref : public object_reference
{
public:
        constexpr object_ref() = default;

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        explicit object_ref(_In_opt_ T *obj, _In_ bool add_ref = true) :
                object_reference(obj, add_ref) {}

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        explicit object_ref(_In_opt_ T *obj, _In_ bool defer_delete, _In_ bool add_ref) :
                object_reference(obj, defer_delete, add_ref) {}

        constexpr T* get(this auto&& self) { return self.object_reference::template get<T>(); }
        constexpr T* operator ->(this auto&& self) { auto p = self.get(); NT_ASSERT(p); return p; }
        constexpr T& operator *(this auto&& self) { auto p = self.get(); NT_ASSERT(p); return *p; }

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        void reset(_In_opt_ T *obj = nullptr, _In_ bool add_ref = true)
        {
                object_reference::reset(obj, add_ref);
        }

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        void reset(_In_opt_ T *obj, _In_ bool defer_delete, _In_ bool add_ref)
        {
                object_reference::reset(obj, defer_delete, add_ref);
        }

        _IRQL_requires_same_
        _IRQL_requires_max_(DISPATCH_LEVEL)
        T* release() { return static_cast<T*>(object_reference::release()); }
};

class fast_mutex
{
public:
        _IRQL_requires_max_(APC_LEVEL)
        _IRQL_raises_(APC_LEVEL)
        _IRQL_saves_global_(OldIrql, this)
        _Acquires_lock_(this->m_lock)
        [[nodiscard]] explicit fast_mutex(
                _Inout_
                _Requires_lock_not_held_(_Curr_)
                FAST_MUTEX &lock) : m_lock(lock)
        {
                ExAcquireFastMutex(&m_lock);
        }

        _IRQL_requires_(APC_LEVEL)
        _IRQL_restores_global_(OldIrql, this)
        _Requires_lock_held_(this->m_lock)
        _Releases_lock_(this->m_lock)
        ~fast_mutex() { ExReleaseFastMutex(&m_lock); }

        fast_mutex(_In_ const fast_mutex&) = delete;
        fast_mutex& operator =(_In_ const fast_mutex&) = delete;

private:
        FAST_MUTEX &m_lock;
};

class spin_lock
{
public:
        _IRQL_requires_max_(DISPATCH_LEVEL)
        _IRQL_raises_(DISPATCH_LEVEL)
        _IRQL_saves_global_(OldIrql, this)
        _Acquires_lock_(this->m_lock)
        [[nodiscard]] explicit spin_lock(
                _Inout_
                _Requires_lock_not_held_(_Curr_)
                KSPIN_LOCK &lock) : m_lock(lock)
        {
                KeAcquireSpinLock(&m_lock, &m_irql);
        }

        _IRQL_requires_(DISPATCH_LEVEL)
        _IRQL_restores_global_(OldIrql, this)
        _Requires_lock_held_(this->m_lock)
        _Releases_lock_(this->m_lock)
        ~spin_lock() { KeReleaseSpinLock(&m_lock, m_irql); }

        spin_lock(_In_ const spin_lock&) = delete;
        spin_lock& operator =(_In_ const spin_lock&) = delete;

private:
        KSPIN_LOCK &m_lock;
        KIRQL m_irql{};
};

} // namespace wdm
