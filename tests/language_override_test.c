#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "compat/nsofile.h"
#include "fixes.h"

static void put32(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}
static void put64(uint8_t *p, uint64_t v) {
    put32(p,(uint32_t)v); put32(p+4,(uint32_t)(v>>32));
}
static int fail(const char *why) { fprintf(stderr,"FAIL: %s\n",why); return 1; }

static int test_64bit_language_override(void) {
    enum { IMAGE=0x10000, MOD0=0x100, DYNAMIC=0x1000, JMPREL=0x5000,
           SYMTAB=0x6000, STRTAB=0x7000, HASH=0x8000, SLOT=0x9000, TEXT=0x4000 };
    NsoImage nso={0};
    nso.image=calloc(1,IMAGE);
    if(!nso.image) return fail("alloc 64-bit fixture");
    nso.image_size=IMAGE; nso.size[0]=TEXT;
    put32(nso.image+4,MOD0);
    memcpy(nso.image+MOD0,"MOD0",4);
    put32(nso.image+MOD0+4,DYNAMIC-MOD0);
    for(uint32_t i=0;i<150;i++) {
        put64(nso.image+DYNAMIC+i*16,1);       /* DT_NEEDED */
        put64(nso.image+DYNAMIC+i*16+8,0x100+i);
    }
    uint32_t at=DYNAMIC+150*16;
    put64(nso.image+at+0*16,23); put64(nso.image+at+0*16+8,JMPREL); /* DT_JMPREL */
    put64(nso.image+at+1*16,2);  put64(nso.image+at+1*16+8,24);     /* DT_PLTRELSZ */
    put64(nso.image+at+2*16,6);  put64(nso.image+at+2*16+8,SYMTAB); /* DT_SYMTAB */
    put64(nso.image+at+3*16,5);  put64(nso.image+at+3*16+8,STRTAB); /* DT_STRTAB */
    put64(nso.image+at+4*16,10); put64(nso.image+at+4*16+8,64);     /* DT_STRSZ */
    put64(nso.image+at+5*16,4);  put64(nso.image+at+5*16+8,HASH);   /* DT_HASH */
    put64(nso.image+at+6*16,0);  put64(nso.image+at+6*16+8,0);      /* DT_NULL */

    put32(nso.image+HASH,1); put32(nso.image+HASH+4,2);             /* one bucket, two symbols */
    put32(nso.image+SYMTAB+24,1);                                   /* symbol 1 name offset */
    put64(nso.image+SYMTAB+24+8,0);                                 /* undefined import */
    static const char symbol[]="\0_ZN2nn2oe18GetDesiredLanguageEv\0";
    memcpy(nso.image+STRTAB,symbol,sizeof(symbol));
    put64(nso.image+JMPREL,SLOT);
    put64(nso.image+JMPREL+8,((uint64_t)1<<32)|1026u);              /* symbol 1, JUMP_SLOT */
    put64(nso.image+JMPREL+16,0);

    /* adrp x16 -> page SLOT; ldr x17,[x16]; add x16,x16,#0; br x17 */
    const uint32_t pages=(SLOT>>12)-(0x2000>>12);
    const uint32_t adrp=0x90000010u|((pages&3u)<<29)|((pages>>2)<<5);
    put32(nso.image+0x2000,adrp);
    put32(nso.image+0x2004,0xF9400211u);
    put32(nso.image+0x2008,0x91000210u);
    put32(nso.image+0x200c,0xD61F0220u);

    if(nso_is32(&nso)) { free(nso.image); return fail("64-bit dynamic table misclassified as 32-bit"); }
    int patched=fixes_language_override(&nso,fixes_language_code("ru"));
    if(patched!=1) { free(nso.image); fprintf(stderr,"got patched=%d\n",patched); return fail("language import not found after >128 dynamic entries"); }
    if(*(uint32_t *)(nso.image+0x2000)!=0x58000040u || *(uint32_t *)(nso.image+0x2004)!=0xD65F03C0u ||
       *(uint64_t *)(nso.image+0x2008)!=fixes_language_code("ru")) {
        free(nso.image); return fail("language thunk bytes are incorrect");
    }
    free(nso.image);
    return 0;
}

static int test_32bit_detection_after_64_entries(void) {
    enum { IMAGE=0x10000, MOD0=0x100, DYNAMIC=0x1000 };
    NsoImage nso={0}; nso.image=calloc(1,IMAGE);
    if(!nso.image) return fail("alloc 32-bit fixture");
    nso.image_size=IMAGE; put32(nso.image+4,MOD0); memcpy(nso.image+MOD0,"MOD0",4);
    put32(nso.image+MOD0+4,DYNAMIC-MOD0);
    for(uint32_t i=0;i<150;i++) { put32(nso.image+DYNAMIC+i*8,1); put32(nso.image+DYNAMIC+i*8+4,0x100+i); }
    put32(nso.image+DYNAMIC+150*8,6); put32(nso.image+DYNAMIC+150*8+4,0x6000);
    put32(nso.image+DYNAMIC+151*8,5); put32(nso.image+DYNAMIC+151*8+4,0x7000);
    put32(nso.image+DYNAMIC+152*8,0); put32(nso.image+DYNAMIC+152*8+4,0);
    int is32=nso_is32(&nso); free(nso.image);
    if(!is32) return fail("32-bit dynamic table misclassified when tags follow 64 entries");
    return 0;
}

int main(void) {
    if(test_64bit_language_override()) return 1;
    if(test_32bit_detection_after_64_entries()) return 1;
    puts("PASS: per-game language override and 32/64-bit detection with long dynamic tables");
    return 0;
}
