/*
 * Copyright (c) 2022-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

namespace usbip
{

/*
 * Full specialization of this function must be defined for each used handle type.
 */
template<typename Handle, typename Tag>
void close_handle(Handle, Tag) noexcept;


template<typename HandleTraits>
class generic_handle
{
public:
        static auto None() noexcept { return HandleTraits::invalid(); }

        using type = decltype(None());
        using tag_type = HandleTraits;

        generic_handle() noexcept = default;
        explicit generic_handle(type h) noexcept : m_handle(h) {}

        ~generic_handle()
        {
                if (*this) {
                        close_handle(m_handle, tag_type{});
                }
        }

        generic_handle(const generic_handle&) = delete;
        generic_handle& operator=(const generic_handle&) = delete;

        generic_handle(generic_handle&& h) noexcept : m_handle(h.release()) {}

        auto& operator=(generic_handle&& h) noexcept
        {
                reset(h.release());
                return *this;
        }

        explicit operator bool() const noexcept { return m_handle != None(); }
        auto operator !() const noexcept { return m_handle == None(); }

        auto get() const noexcept { return m_handle; }

        template<typename T>
        auto get() const noexcept { return static_cast<T>(m_handle); }

        auto release() noexcept { return do_release(); }

        template<typename T>
        auto release() noexcept { return static_cast<T>(do_release()); }

        void reset(type h = None()) noexcept
        {
                if (m_handle != h) {
                        generic_handle(h).swap(*this);
                }

        }

        void close() noexcept { reset(); }

        void swap(generic_handle &h) noexcept
        {
                auto tmp = h.m_handle;
                h.m_handle = m_handle;
                m_handle = tmp;
        }

private:
        type m_handle = None();

        type do_release() noexcept
        {
                auto h = m_handle;
                m_handle = None();
                return h;
        }
};


template<typename HandleTraits>
inline void swap(generic_handle<HandleTraits> &a, generic_handle<HandleTraits> &b) noexcept
{
        a.swap(b);
}

template<typename HandleTraits>
inline bool operator==(const generic_handle<HandleTraits> &a, const generic_handle<HandleTraits> &b) noexcept
{
        return a.get() == b.get();
}

/*
 * Required for C++17 compatibility (public API target): C++20 synthesizes
 * operator!= from operator==, but C++17 does not.
 */
template<typename HandleTraits>
inline bool operator!=(const generic_handle<HandleTraits> &a, const generic_handle<HandleTraits> &b) noexcept
{
        return !(a == b);
}

} // namespace usbip
