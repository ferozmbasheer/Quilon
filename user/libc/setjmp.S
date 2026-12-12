/* setjmp / longjmp for i386 cdecl.  jmp_buf layout (words):
 *   0 ebx  1 esi  2 edi  3 ebp  4 esp (after return)  5 eip (return address) */
.text
.global setjmp
setjmp:
    movl 4(%esp), %eax
    movl %ebx,  0(%eax)
    movl %esi,  4(%eax)
    movl %edi,  8(%eax)
    movl %ebp, 12(%eax)
    leal 4(%esp), %ecx          /* esp as the caller will see it after ret */
    movl %ecx, 16(%eax)
    movl 0(%esp), %ecx          /* return address */
    movl %ecx, 20(%eax)
    xorl %eax, %eax
    ret

.global longjmp
longjmp:
    movl 4(%esp), %edx          /* env */
    movl 8(%esp), %eax          /* val */
    testl %eax, %eax
    jnz 1f
    incl %eax                   /* longjmp(env, 0) returns 1 */
1:  movl  0(%edx), %ebx
    movl  4(%edx), %esi
    movl  8(%edx), %edi
    movl 12(%edx), %ebp
    movl 16(%edx), %esp
    jmp  *20(%edx)
