#ifndef MESSER_CHECK_H
#define MESSER_CHECK_H

#include "ast.h"

/* Built-in types (singletons: compare with ==). */
extern Type type_error, type_void, type_bool, type_txt;
extern Type type_i8, type_i16, type_i32, type_i64;
extern Type type_u8, type_u16, type_u32, type_u64;
extern Type type_f32, type_f64;
extern Type type_errval;

bool type_is_int(const Type *t);
bool type_is_float(const Type *t);
bool type_is_numeric(const Type *t);
bool type_is_managed(const Type *t); /* needs retain/release (txt, lists, structs holding them) */
bool type_is_comparable(const Type *t); /* supports == and != */
bool type_is_orderable(const Type *t);  /* supports < and sorting */

/* list[T] types are unique: list_of(t) == list_of(t). */
Type *list_of(Type *elem);
int list_type_count(void);
Type *list_type_at(int i); /* in creation order: element types come first */

/* T? types are unique too. */
Type *option_of(Type *inner);
int option_type_count(void);
Type *option_type_at(int i);

/* dict[K, V] types are unique; keys must be integers, txt or bool. */
Type *dict_of(Type *key, Type *val);
int dict_type_count(void);
Type *dict_type_at(int i);
bool type_is_hashable(const Type *t);

/* Every (struct, interface) pair the program converts between. */
int iface_impl_count(void);
void iface_impl_at(int i, StructDecl **s, IfaceDecl **f);

/* (T1, T2, ...) types are unique too. */
Type *tuple_of(Type **elems, int n);
int tuple_type_count(void);
Type *tuple_type_at(int i);

/* fn(T1, T2) -> R types are unique too (R may be the void type). */
Type *fn_type_of(Type **params, int n, Type *ret);
int fn_type_count(void);
Type *fn_type_at(int i);

/* Named functions used as values (they need a small wrapper in C). */
int fn_value_count(void);
FnDecl *fn_value_at(int i);

/* ptr[T] types (raw pointers, unsafe only) are unique too. */
Type *ptr_of(Type *elem);
int ptr_type_count(void);
Type *ptr_type_at(int i);

/* task[R] types (spawn f(...); R is f's return type, maybe R! or nothing). */
Type *task_of(Type *result);
int task_type_count(void);
Type *task_type_at(int i);

/* channel[T] types. */
Type *chan_of(Type *elem);
int chan_type_count(void);
Type *chan_type_at(int i);

/* T! types (T may be the void type, for functions declared `-> !`). */
Type *result_of(Type *inner);
int result_type_count(void);
Type *result_type_at(int i);

/* A parsed format spec: "{x:>8.2}" -> align '>', width 8, precision 2. */
typedef struct {
    char align;     /* 0, '<', '>' or '^' */
    bool zero;      /* pad numbers with zeros */
    int width;      /* 0 = none */
    int precision;  /* -1 = none */
} FormatSpec;

/* Returns false if the spec is malformed. */
bool parse_format_spec(const char *spec, FormatSpec *out);

/* Resolve names, infer and check types, and annotate the tree for code
   generation. Returns true when there were no errors. */
bool check_module(Module *m, Arena *arena, Diags *diags);

#endif
