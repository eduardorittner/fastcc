// The builtin macros
__FILE__ __LINE__ __BASE_FILE__ __FILE_NAME__ __INCLUDE_LEVEL__
__COUNTER__ __COUNTER__ __COUNTER__
#define line() __LINE__
line()
line(
)
#define multi(a, b) __LINE__ a b
multi(1,
2) __LINE__
__DATE__ __TIME__
#line 100
__LINE__
#line 200 "renamed.c"
__LINE__ __FILE__ __FILE_NAME__
# 300 "gnu.c"
__LINE__ __FILE__
#if __has_attribute(noreturn) && __has_attribute(__noreturn__) && !__has_attribute(nonsense)
has_attribute
#endif
#if __has_builtin(__builtin_expect) && !__has_builtin(nonsense) && __has_builtin(__has_builtin)
has_builtin
#endif
__has_c_attribute(nodiscard) __has_c_attribute(gnu::packed) __has_c_attribute(deprecated)
#if __has_feature(c_static_assert) && __has_extension(c_generic_selections)
has_feature
#endif
#if __has_include("builtins.c") && !__has_include("nonexistent.h") && __has_include_next("builtins.c")
has_include
#endif
#if __is_identifier(foo) && !__is_identifier(int)
is_identifier
#endif
#if __is_target_arch(arm64) || __is_target_arch(x86_64)
target
#endif
#ifdef __FILE__
defined_file
#endif
#if defined(__has_include) && defined __has_attribute
defined_has
#endif
