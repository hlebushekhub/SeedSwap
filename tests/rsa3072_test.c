#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "dumpcheck.h"
static uint8_t *load(const char *p, size_t want) {
    FILE *f=fopen(p,"rb"); if(!f) return NULL;
    uint8_t *b=malloc(want); if(!b){fclose(f);return NULL;}
    size_t n=fread(b,1,want,f); int extra=fgetc(f); fclose(f);
    if(n!=want || extra!=EOF){free(b);return NULL;} return b;
}
int main(int argc,char **argv) {
    if(argc!=4){fprintf(stderr,"usage: test modulus.bin signature.bin message.bin\n");return 2;}
    uint8_t *n=load(argv[1],384), *s=load(argv[2],384);
    FILE *f=fopen(argv[3],"rb"); if(!n||!s||!f){fprintf(stderr,"input read failed\n");return 1;}
    fseek(f,0,SEEK_END); long len=ftell(f); fseek(f,0,SEEK_SET);
    uint8_t *m=malloc((size_t)len+1); if(!m){fclose(f);return 1;}
    if(fread(m,1,(size_t)len,f)!=(size_t)len){fclose(f);return 1;} fclose(f);
    bool ok=rsa3072_pss_sha256_verify(n,s,m,(size_t)len);
    if(!ok){fprintf(stderr,"RSA3072 PSS valid signature rejected\n");return 1;}
    m[0]^=1;
    if(rsa3072_pss_sha256_verify(n,s,m,(size_t)len)){fprintf(stderr,"RSA3072 PSS accepted a tampered message\n");return 1;}
    puts("RSA-3072 PSS/SHA-256: valid signature accepted; tampered message rejected");
    free(n);free(s);free(m);return 0;
}