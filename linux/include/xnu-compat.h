/* In front of every kernel source file. Apple's compiler can describe a type's layout to the kernel's allocator; the open one cannot,
 * so every type counts as one that holds both pointers and data ("12": the kernel's words for that), which is always safe. */
#if !defined(__ASSEMBLER__) && !defined(ASSEMBLER) && !defined(XNU_NO_TYPE_BUILTINS)
#define XNU_NO_TYPE_BUILTINS 1
#define __builtin_xnu_type_signature(type) "12"
#define __builtin_xnu_type_summary(type) (2u | 4u)
#ifdef __cplusplus
#define __builtin_xnu_types_compatible(a, b) __is_same(a, b)
#else
#define __builtin_xnu_types_compatible(a, b) __builtin_types_compatible_p(a, b)
#endif
#endif
