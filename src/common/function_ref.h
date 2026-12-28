#pragma once

#include <memory>
#include <type_traits>
#include <utility>

namespace mapsql
{

// A callable passed down a call and not kept: a pointer to it and a function to call it with,
// two words that never allocate, where a std::function copies a lambda with more than two
// pointers' worth of captures to the heap. The callable must outlive the FunctionRef, so it is
// for parameters, not for members or anything stored. It takes callable objects (lambdas); a
// plain function goes in a lambda.
template <typename Signature>
class FunctionRef;

template <typename R, typename... Args>
class FunctionRef<R(Args...)>
{
public:
    // Implicit, as std::function's is, so a lambda passes as it is.
    template <typename F>
        requires(!std::is_same_v<std::remove_cvref_t<F>, FunctionRef> &&
                 std::is_object_v<std::remove_reference_t<F>> &&
                 std::is_invocable_r_v<R, F &, Args...>)
    FunctionRef(F &&callable) noexcept
        : callable_(const_cast<void *>(static_cast<const void *>(std::addressof(callable)))),
          call_(
              [](void *object, Args... args) -> R
              {
                  return (*static_cast<std::remove_reference_t<F> *>(object))(
                      std::forward<Args>(args)...);
              })
    {
    }

    R operator()(Args... args) const { return call_(callable_, std::forward<Args>(args)...); }

private:
    void *callable_;
    R (*call_)(void *, Args...);
};

} // namespace mapsql
