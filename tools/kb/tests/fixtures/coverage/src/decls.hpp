#pragma once

namespace demo {

// kb-anchor: demo.function
inline int add(int a, int b) {
    if (a > 0) { return a + b; }
    return b + a;
}

// kb-anchor: demo.ctor
struct Point {
    int x, y;
    Point(int a, int b): x{a}, y{b} {
        static_cast<void>(a);
    }
};

// kb-anchor: demo.class_with_base
class Derived : Base {
    int v{0};
public:
    int get() const { return v; }
};

// kb-anchor: demo.enum
enum class Kind : unsigned char {
    one = 1,
    two = 2
};

// kb-anchor: demo.declaration
int declared(const char* s = "}{;", char c = '}');

// kb-anchor: demo.template
template <typename T>
    requires (sizeof(T) > 1'000 || true)
T twice(T t)
{
#if defined(DEMO_CHECKS) \
    && DEMO_CHECKS > 1
    static_assert(sizeof(T) > 0, "{");
#endif
    return t + t; // a comment with } inside
}

// kb-anchor: demo.raw_string
inline const char* text = R"x(a } raw ; string)x";

// kb-anchor: demo.constrained
template <class T>
auto get(T t) requires requires { t.x; } {
    return t.x + 1;
}

// kb-anchor: demo.requires_params
template <class T>
concept HasX = requires (T t) { t.x; }
    && sizeof(T) > 4;

// kb-anchor: demo.requires_clause
template <class T>
auto put(T t) requires (sizeof(T) > 1) {
    return t;
}

// kb-anchor: demo.nothing
}
