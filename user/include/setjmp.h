#ifndef _SETJMP_H
#define _SETJMP_H
/* rbx, rbp, r12, r13, r14, r15, rsp, rip; then a saved-mask flag and the mask (sigsetjmp). */
typedef long jmp_buf[8];
typedef long sigjmp_buf[10];
int setjmp(jmp_buf env) __attribute__((returns_twice));
_Noreturn void longjmp(jmp_buf env, int val);
int _setjmp(jmp_buf env) __attribute__((returns_twice));
_Noreturn void _longjmp(jmp_buf env, int val);
int sigsetjmp(sigjmp_buf env, int savemask) __attribute__((returns_twice));
_Noreturn void siglongjmp(sigjmp_buf env, int val);
#endif
