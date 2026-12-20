// Independent x86-64 checks for differences seen with Unicorn 2.1.4.
// On Apple Silicon these use Rosetta, not a native Intel processor.
#include <stdint.h>
#include <stdio.h>

int main(void) {
    uint32_t nan = 0x7fc01234, other = 0xffffffff, sum, trunc32;
    uint64_t flags, trunc64, adjustment, tan_bits;
    uint16_t sw;
    __asm__ volatile("mov $0x7fffffff, %%eax; add $1, %%eax; fld1; fldz; fucomip; "
                     "fstp %%st(0); pushfq; popq %0" : "=r"(flags) :: "rax", "cc", "st");
    const uint32_t inputs[] = {nan, 0x7f800000, 0x7fffffff, other};
    for (unsigned j = 0; j < 4; j++) {
        __asm__ volatile("flds %1; fisttpl %0" : "=m"(trunc32) : "m"(inputs[j]) : "st");
        __asm__ volatile("flds %1; fisttpq %0" : "=m"(trunc64) : "m"(inputs[j]) : "st");
        printf("FISTTP %x -> %x %llx\n", inputs[j], trunc32, (unsigned long long)trunc64);
    }
    __asm__ volatile("fld1; fptan; fstp %%st(0); fstpl %0" : "=m"(tan_bits) :: "st");
    __asm__ volatile("movd %1,%%xmm0; movd %2,%%xmm1; addss %%xmm1,%%xmm0; movd %%xmm0,%0"
                     : "=r"(sum) : "r"(nan), "r"(other) : "xmm0", "xmm1");
    __asm__ volatile("fnclex; fld1; fldz; fdivrp; fnstsw %%ax; fstp %%st(0); fnclex" : "=a"(sw) :: "st");
    // Leave space in both directions for the transient stack change, then restore RSP.
    __asm__ volatile("mov %%rsp, %%r11; sub $65536, %%rsp; mov %%rsp, %%r10; "
                     "call 1f; jmp 2f; 1: ret $0x8114; 2: mov %%rsp, %0; mov %%r11, %%rsp; sub %%r10, %0"
                     : "=r"(adjustment) :: "cc", "r10", "r11", "memory");
    printf("FUCOMIP %llx FPTAN %llx ADDSS %x FDIV-ZE %u RET %llx\n",
           (unsigned long long)(flags & 0x8d5), (unsigned long long)tan_bits,
           sum, sw & 4, (unsigned long long)adjustment);
    return 0;
}
