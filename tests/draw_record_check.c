// Synthetic modules and a small evaluator exercise the emitted address checks without a GPU or game files.
#include "vk_draw_record.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define H(op,n) ((uint32_t)(n)<<16|(op))
static const uint32_t module[]={
    0x07230203,0x00010400,0,22,0,
    H(17,2),1, H(14,3),0,1,
    H(15,6),0,14,0x6e69616d,0,13,
    H(5,4),13,0x6b6e6162,0,
    H(71,3),10,2, H(72,5),10,0,35,0,
    H(71,4),9,6,16, H(71,4),13,34,0, H(71,4),13,33,3,
    H(71,3),21,42,
    H(19,2),1, H(33,3),2,1, H(21,4),3,32,0, H(22,3),4,32,
    H(23,4),5,4,4, H(43,4),3,6,0, H(43,4),3,7,1, H(43,4),3,8,4,
    H(28,4),9,5,8, H(30,3),10,9, H(32,4),11,2,10,
    H(32,4),12,2,4, H(32,4),18,2,5, H(59,4),11,13,2,
    H(54,5),1,14,0,2, H(248,2),15,
    H(65,7),12,16,13,6,7,6, H(61,4),4,17,16,
    H(65,6),18,19,13,6,6, H(61,4),5,20,19,
    H(129,5),4,21,17,17, H(253,1), H(56,1)
};
static int failures;
#define CHECK(c,m) do { if (!(c)) { fprintf(stderr,"draw_record: %s\n",m); failures++; } } while(0)

static void invalid_targets(const char *text, const char *why) {
    uint8_t targets[VK_DRAW_RECORD_MAX_TARGETS][32], before[VK_DRAW_RECORD_MAX_TARGETS][32];
    memset(targets, 0xa5, sizeof targets);
    memcpy(before, targets, sizeof before);
    CHECK(!vk_draw_record_targets_parse(text, targets), why);
    CHECK(!memcmp(targets, before, sizeof targets), "invalid target list leaves output unchanged");
}

static void target_list(char *out, int count) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < count; i++) {
        char *p = out + 65 * i;
        memset(p, '0', 64);
        for (int k = 0; k < 8; k++) p[63 - k] = hex[((unsigned)(i + 1) >> (4 * k)) & 15];
        p[64] = i + 1 == count ? 0 : ',';
    }
}

static void targets_check(void) {
    static const char single[] = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    static const uint8_t bytes[] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
    uint8_t targets[VK_DRAW_RECORD_MAX_TARGETS][32];
    memset(targets, 0xa5, sizeof targets);
    CHECK(vk_draw_record_targets_parse(single, targets) == 1, "single target accepted");
    for (int i = 0; i < 32; i++) CHECK(targets[0][i] == bytes[i % 8], "target bytes decoded in order");
    CHECK(targets[1][0] == 0xa5 && targets[VK_DRAW_RECORD_MAX_TARGETS - 1][31] == 0xa5, "unused target rows untouched");
    char list[(VK_DRAW_RECORD_MAX_TARGETS + 1) * 65];
    target_list(list, 2);
    CHECK(vk_draw_record_targets_parse(list, targets) == 2 && targets[0][31] == 1 && targets[1][31] == 2,
          "multiple targets preserve order");
    target_list(list, VK_DRAW_RECORD_MAX_TARGETS);
    CHECK(vk_draw_record_targets_parse(list, targets) == VK_DRAW_RECORD_MAX_TARGETS, "maximum target count accepted");
    for (int i = 0; i < VK_DRAW_RECORD_MAX_TARGETS; i++) {
        for (int j = 0; j < 28; j++) CHECK(!targets[i][j], "maximum target list retains leading zeros");
        uint32_t value = (uint32_t)targets[i][28] << 24 | (uint32_t)targets[i][29] << 16 |
                         (uint32_t)targets[i][30] << 8 | targets[i][31];
        CHECK(value == (uint32_t)i + 1, "maximum target list decodes each ID");
    }
    target_list(list, VK_DRAW_RECORD_MAX_TARGETS + 1);
    invalid_targets(list, "one target beyond capacity rejected");
    target_list(list, VK_DRAW_RECORD_MAX_TARGETS);
    memcpy(list + (VK_DRAW_RECORD_MAX_TARGETS - 1) * 65, list, 64);
    invalid_targets(list, "duplicate at maximum list boundary rejected");
    invalid_targets(NULL, "NULL target text rejected");
    invalid_targets("", "empty target list rejected");
    invalid_targets(",", "empty target rejected");
    CHECK(!vk_draw_record_targets_parse(single, NULL), "NULL target output rejected");
    memcpy(list, single, sizeof single);
    list[63] = 0;
    invalid_targets(list, "short target rejected");
    memcpy(list, single, sizeof single);
    list[64] = '0', list[65] = 0;
    invalid_targets(list, "long target rejected");
    memcpy(list, single, sizeof single);
    list[10] = 'A';
    invalid_targets(list, "uppercase hex rejected");
    list[10] = 'g';
    invalid_targets(list, "nonhex target rejected");
    list[10] = ' ';
    invalid_targets(list, "embedded whitespace rejected");
    list[10] = (char)0xff;
    invalid_targets(list, "non-ASCII target rejected");
    snprintf(list, sizeof list, "%s,", single);
    invalid_targets(list, "trailing comma rejected");
    snprintf(list, sizeof list, ",%s", single);
    invalid_targets(list, "leading comma rejected");
    snprintf(list, sizeof list, "%s,,%s", single, single);
    invalid_targets(list, "empty middle target rejected");
    snprintf(list, sizeof list, "%s,%s", single, single);
    invalid_targets(list, "duplicate target rejected");
    snprintf(list, sizeof list, "%s;00", single);
    invalid_targets(list, "wrong separator rejected");
    snprintf(list, sizeof list, "%s,00", single);
    invalid_targets(list, "malformed later target rejected without partial output");
    snprintf(list, sizeof list, " %s", single);
    invalid_targets(list, "leading whitespace rejected");
    snprintf(list, sizeof list, "%s\n", single);
    invalid_targets(list, "trailing whitespace rejected");
}

static uint32_t *copy_module(void) { uint32_t *p=malloc(sizeof module); memcpy(p,module,sizeof module); return p; }
static size_t find(uint32_t *w,size_t n,uint32_t op,uint32_t result) {
    for (size_t i=5;i<n;i+=w[i]>>16)
        if ((w[i]&65535)==op && (w[i]>>16)>=3 && w[i+2]==result) return i;
    return 0;
}
static uint64_t memory(uint64_t address,int wide,uint64_t base,uint32_t range,uint32_t push_offset,int *bad) {
    // Only the stage's own push-constant half is readable: accidentally selecting the other half fails the test.
    if (address==0x4000+push_offset && wide) return 0x1000;
    if (address==0x1000) return 0x3000;
    if (address==0x1010) return base;
    if (address==0x1018) return range;
    if (address==0x3000 && !wide) return 0;
    static const uint32_t data[5]={0x80000000u,0x7fc12345u,0x7f800000u,0xffffffffu,0x3f800000u};
    if (!wide && address>=0x2000 && address<0x2014 && !(address&3)) return data[(address-0x2000)/4];
    *bad=1; return 0;
}
static void evaluate(const uint32_t *w,size_t n,uint32_t push_offset,uint64_t base,uint32_t range,
                     uint32_t scalar,uint32_t vector[4]) {
    uint32_t bound=w[3],pc=0;
    uint64_t *v=calloc(bound,sizeof *v); uint32_t (*vec)[4]=calloc(bound,sizeof *vec);
    uint32_t *width=calloc(bound,sizeof *width); int bad=0;
    for (size_t i=5;i<n;i+=w[i]>>16) {
        uint32_t op=w[i]&65535,l=w[i]>>16; const uint32_t *a=w+i;
        if (op==21) width[a[1]]=a[2];
        else if (op==43) v[a[2]]=a[3]|(l==5?(uint64_t)a[4]<<32:0);
        else if (op==59 && a[3]==9) pc=a[2];
        else if (op==65) { CHECK(a[3]==pc,"only push-constant access chains remain"); v[a[2]]=0x4000+v[a[4]]*8; }
        else if (op==61) v[a[2]]=memory(v[a[3]],width[a[1]]==64,base,range,push_offset,&bad);
        else if (op==113 || op==120 || op==124 || op==83) v[a[2]]=v[a[3]];
        else if (op==128) v[a[2]]=v[a[3]]+v[a[4]];
        else if (op==174) v[a[2]]=v[a[3]]>=v[a[4]];
        else if (op==171) v[a[2]]=v[a[3]]!=v[a[4]];
        else if (op==167) v[a[2]]=v[a[3]]&&v[a[4]];
        else if (op==169) v[a[2]]=v[a[3]]?v[a[4]]:v[a[5]];
        else if (op==80) for (uint32_t j=3;j<l;j++) vec[a[2]][j-3]=(uint32_t)v[a[j]];
    }
    CHECK(!bad,"generated code never dereferences an invalid address");
    CHECK((uint32_t)v[17]==scalar,"scalar bits match bounded source");
    CHECK(!memcmp(vec[20],vector,16),"vector bits and per-component bounds match");
    free(width); free(vec); free(v);
}
static void write_module(const char *path,const uint32_t *w,uint64_t n) {
    FILE *f=fopen(path,"wb");
    CHECK(f!=NULL,"open validation output");
    if (f) { CHECK(fwrite(w,4,(size_t)n,f)==n,"write validation output"); fclose(f); }
}
static uint32_t *fragment_module(uint64_t *count) {
    uint64_t n=sizeof module/4;
    uint32_t *w=malloc(sizeof module+3*4);
    size_t ep=find((uint32_t *)module,(size_t)n,15,14),at=ep+(module[ep]>>16);
    memcpy(w,module,at*4);
    w[ep+1]=4; // Fragment
    w[at]=H(16,3); w[at+1]=14; w[at+2]=7; // OriginUpperLeft
    memcpy(w+at+3,module+at,(n-at)*4);
    *count=n+3;
    return w;
}
int main(int argc,char **argv) {
    targets_check();
    const uint64_t n=sizeof module/4; char err[160]; VkDrawRecordAnalysis a;
    CHECK(vk_draw_record_analyze(module,n,&a,err,sizeof err),"valid module analyzes");
    if (a.n_bindings && a.bindings[0].reason)
        fprintf(stderr,"draw_record: candidate rejected: %s\n",vk_draw_record_reason(a.bindings[0].reason));
    CHECK(a.n_bindings==1 && a.bindings[0].reason==VK_DR_OK,"one eligible binding");
    CHECK(a.bindings[0].max_byte_end==20 && a.bindings[0].load_count==2,"required byte span and load count");
    uint64_t out_n=0; uint32_t *out=vk_draw_record_transform(module,n,a.bindings,1,0,&out_n,err,sizeof err);
    CHECK(out!=NULL,err);
    if (out) {
        uint32_t full[4]={0x80000000u,0x7fc12345u,0x7f800000u,0xffffffffu},partial[4]={0x80000000u,0x7fc12345u,0,0},zero[4]={0};
        evaluate(out,(size_t)out_n,0,0x2000,20,0x3f800000,full);
        evaluate(out,(size_t)out_n,0,0x2000,16,0,full);
        evaluate(out,(size_t)out_n,0,0x2000,8,0,partial);
        evaluate(out,(size_t)out_n,0,0x2000,3,0,zero);
        evaluate(out,(size_t)out_n,0,0x2000,0,0,zero);
        evaluate(out,(size_t)out_n,0,0,20,0,zero);
        evaluate(out,(size_t)out_n,0,UINT64_MAX-3,20,0,zero);
        CHECK(!find(out,(size_t)out_n,59,13),"old uniform variable removed");
        CHECK(!find(out,(size_t)out_n,65,16) && !find(out,(size_t)out_n,65,19),"old uniform chains removed");
        size_t math=find(out,(size_t)out_n,129,21);
        CHECK(math && !memcmp(out+math,(uint32_t[]){H(129,5),4,21,17,17},20),"guest arithmetic unchanged");
        for (size_t i=5;i<out_n;i+=out[i]>>16)
            CHECK(!((out[i]&65535)==71 && out[i+1]==13),"old uniform decorations removed");
        if (argc>=2) write_module(argv[1],out,out_n);
        free(out);
    }
    uint64_t fragment_n;
    uint32_t *fragment=fragment_module(&fragment_n);
    CHECK(vk_draw_record_analyze(fragment,fragment_n,&a,err,sizeof err) && a.stage==4 &&
          a.n_bindings==1 && a.bindings[0].reason==VK_DR_OK,"fragment module analyzes with eligible bank");
    out=vk_draw_record_transform(fragment,fragment_n,a.bindings,1,8,&out_n,err,sizeof err);
    CHECK(out!=NULL,err);
    if (out) {
        uint32_t full[4]={0x80000000u,0x7fc12345u,0x7f800000u,0xffffffffu},partial[4]={0x80000000u,0x7fc12345u,0,0},zero[4]={0};
        evaluate(out,(size_t)out_n,8,0x2000,20,0x3f800000,full);
        evaluate(out,(size_t)out_n,8,0x2000,16,0,full);
        evaluate(out,(size_t)out_n,8,0x2000,8,0,partial);
        evaluate(out,(size_t)out_n,8,0x2000,0,0,zero);
        evaluate(out,(size_t)out_n,8,0,20,0,zero);
        evaluate(out,(size_t)out_n,8,UINT64_MAX-3,20,0,zero);
        size_t ep=find(out,(size_t)out_n,15,14),mode=find(out,(size_t)out_n,16,7);
        CHECK(ep && out[ep+1]==4 && mode,"fragment execution model and OriginUpperLeft preserved");
        if (argc>=3) write_module(argv[2],out,out_n);
        free(out);
    }
    CHECK(!vk_draw_record_transform(fragment,fragment_n,a.bindings,1,0,&out_n,err,sizeof err),
          "fragment rejects vertex push offset");
    free(fragment);
    uint32_t *m=copy_module(); size_t ac=find(m,(size_t)n,65,16);
    m[ac+5]=17;
    CHECK(vk_draw_record_analyze(m,n,&a,err,sizeof err) && a.bindings[0].reason==VK_DR_DYNAMIC_INDEX,"dynamic index rejected individually");
    CHECK(!vk_draw_record_transform(m,n,a.bindings,1,0,&out_n,err,sizeof err),"unsupported selected bank cannot transform");
    free(m); m=copy_module();
    size_t ld=find(m,(size_t)n,61,17); m[ld]=H(62,4);
    CHECK(vk_draw_record_analyze(m,n,&a,err,sizeof err) && a.bindings[0].reason!=VK_DR_OK,"pointer store/escape rejected");
    free(m); m=copy_module(); size_t var=find(m,(size_t)n,59,13); m[var+3]=9;
    CHECK(!vk_draw_record_analyze(m,n,&a,err,sizeof err),"existing push constants reject module");
    free(m); m=copy_module(); m[5]=0;
    CHECK(!vk_draw_record_analyze(m,n,&a,err,sizeof err),"zero instruction length rejected");
    free(m);
    CHECK(!vk_draw_record_transform(module,n,(VkDrawRecordBinding[]){{.set=0,.binding=3,.row=0}},1,8,&out_n,err,sizeof err),"wrong stage push offset rejected");
    CHECK(!vk_draw_record_transform(module,n,(VkDrawRecordBinding[]){{.set=1,.binding=3,.row=0}},1,0,&out_n,err,sizeof err),
          "reflection mapping with wrong descriptor set rejected");
    CHECK(!vk_draw_record_transform(module,n,(VkDrawRecordBinding[]){{.set=0,.binding=4,.row=0}},1,0,&out_n,err,sizeof err),
          "reflection mapping with absent descriptor binding rejected");
    CHECK(!vk_draw_record_transform(module,n,(VkDrawRecordBinding[]){{.set=0,.binding=3,.row=VK_DRAW_RECORD_MAX_BINDINGS}},
                                    1,0,&out_n,err,sizeof err),"out-of-record row rejected");
    CHECK(!vk_draw_record_transform(module,n,(VkDrawRecordBinding[]){{.set=0,.binding=3,.row=0},{.set=0,.binding=3,.row=1}},
                                    2,0,&out_n,err,sizeof err),"duplicate reflection mapping rejected");
    printf("draw_record: %d failures\n",failures); return failures!=0;
}
