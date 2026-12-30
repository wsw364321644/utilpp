#pragma once
#include <concepts>
#include <functional>
#include <type_traits>
#include <utility>

template<class F>
concept ExitFunction =
std::invocable<F&> &&
std::same_as<std::invoke_result_t<F&>, void>;

typedef struct FunctionExitHelper_t {
    template<class F>
        requires std::invocable<F&>&&
    std::same_as<std::invoke_result_t<F&>, void>
    FunctionExitHelper_t(F&& infunc)
        : func(std::forward<F>(infunc)) {}
    ~FunctionExitHelper_t() {
        if (func) {
            func();
        }
    }
    std::function<void()> func;
}FunctionExitHelper_t;