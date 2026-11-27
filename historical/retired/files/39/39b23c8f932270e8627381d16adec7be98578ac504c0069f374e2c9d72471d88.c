#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "blake3.h"
#include "vectors.h"
int main(void){
 uint8_t*p=malloc(1024*1024); for(size_t i=0;i<1024*1024;i++)p[i]=i%251;
 for(size_t k=0;k<sizeof(vecs)/sizeof(vecs[0]);k++)for(int split=0;split<2;split++){
  blake3_hasher h;blake3_hasher_init(&h);size_t n=vecs[k].n;
  if(!split)blake3_hasher_update(&h,p,n);else for(size_t o=0;o<n;){size_t s=n-o<997?n-o:997;blake3_hasher_update(&h,p+o,s);o+=s;}
  uint8_t out[32];char hex[65];blake3_hasher_finalize(&h,out,32);for(int j=0;j<32;j++)sprintf(hex+2*j,"%02x",out[j]);
  if(strcmp(hex,vecs[k].hex)){printf("fail %zu split%d\n",n,split);return 1;}
 }
 printf("PASS %zu official full256bit vectors, one-shot and chunked\n",sizeof(vecs)/sizeof(vecs[0]));free(p);return 0;
}
