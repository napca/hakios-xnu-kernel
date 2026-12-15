#!/usr/bin/env python3
"""Production bag core + extracted IOKit selector handler, with OpenSSL AES."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'drivers/iokit/MiniAppleKeyStore.cpp').read_text()
method = re.search(r'IOReturn\nAppleKeyStoreUserClient::keysMethod\([^\n]*\)\n\{[\s\S]*?^}', source, re.M)[0]
enums = re.search(r'enum \{[\s\S]*?^};', source, re.M)[0]
harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <openssl/aes.h>
#include <openssl/rand.h>
using aes_encrypt_ctx = AES_KEY;
using aes_decrypt_ctx = AES_KEY;
static void aes_encrypt_key256(const uint8_t *key, AES_KEY *ctx) {assert(!AES_set_encrypt_key(key,256,ctx));}
static void aes_decrypt_key256(const uint8_t *key, AES_KEY *ctx) {assert(!AES_set_decrypt_key(key,256,ctx));}
static void aes_encrypt_cbc(const uint8_t *in,const uint8_t *,int n,uint8_t *out,AES_KEY *ctx) {
 assert(n==1);AES_encrypt(in,out,ctx);
}
static void aes_decrypt_cbc(const uint8_t *in,const uint8_t *,int n,uint8_t *out,AES_KEY *ctx) {
 assert(n==1);AES_decrypt(in,out,ctx);
}
static void read_random(void *p,size_t n) {assert(RAND_bytes((unsigned char*)p,n)==1);}
static int memset_s(void *p,size_t n,int c,size_t len) {assert(len<=n);memset(p,c,len);return 0;}
#include "MiniAKSBag.h"
using IOReturn = int;
enum {kIOReturnSuccess=0,kIOReturnNotPrivileged=1,kIOReturnBadArgument,
 kIOReturnUnsupported,kIOReturnNoResources,kIOReturnNotFound,kIOReturnNotPermitted,
 kIOReturnNotReady,kIOReturnInvalid,kIOReturnNoSpace};
#define kAKSClassPasscodeOnly 12
static int gAKSLock, locked;
static void IOLockLock(int) {assert(!locked);locked=1;}
static void IOLockUnlock(int) {assert(locked);locked=0;}
struct IOMemoryDescriptor {
 uint8_t *p;size_t n;bool short_read=false;bool fail_prepare=false;int prepared=0;
 size_t getLength() {return n;}
 int prepare() {if(fail_prepare)return kIOReturnNotReady;assert(!prepared);prepared=1;return 0;}
 void complete() {assert(prepared);prepared=0;}
 size_t readBytes(size_t off,void *out,size_t len) {
  assert(prepared && off+len<=n);if(short_read)len--;memcpy(out,p+off,len);return len;
 }
};
struct IOExternalMethodArguments {
 uint64_t scalarInput[16]={},scalarOutput[16]={};
 uint32_t scalarInputCount=0,scalarOutputCount=0;
 const void *structureInput=nullptr;size_t structureInputSize=0;
 void *structureOutput=nullptr;size_t structureOutputSize=0;
 IOMemoryDescriptor *structureInputDescriptor=nullptr;
};
struct AppleKeyStoreUserClient {
 bool fDevice=true,fKeychainKeys=false;
 IOReturn keysMethod(uint32_t,IOExternalMethodArguments*);
 static IOReturn answer(IOExternalMethodArguments *a,const uint8_t *p,size_t n) {
  if(!a->structureOutput || a->structureOutputSize<n)return kIOReturnNoSpace;
  memcpy(a->structureOutput,p,n);a->structureOutputSize=n;return 0;
 }
};
'''
tests = r'''
static unsigned cases;
#define CHECK(x) do {assert(x);cases++;} while(0)
static IOExternalMethodArguments make_create() {
 IOExternalMethodArguments a;a.scalarInputCount=6;a.scalarOutputCount=1;a.scalarInput[1]=UINT64_MAX;return a;
}
int main() {
 // RFC3394 section 4.3: 256-bit KEK, 128-bit input.
 uint8_t kek[32],key[16],out[24],plain[16];
 for(unsigned i=0;i<32;i++)kek[i]=i;
 for(unsigned i=0;i<16;i++)key[i]=i*0x11;
 const uint8_t expected[24]={0x64,0xe8,0xc3,0xf9,0xce,0x0f,0x5b,0xa2,0x63,0xe9,0x77,0x79,
 0x05,0x81,0x8a,0x2a,0x93,0xc8,0x19,0x1e,0x7d,0x6e,0x8a,0xe7};
 kwWrap(kek,key,16,out);CHECK(!memcmp(out,expected,24));
 CHECK(kwUnwrap(kek,out,24,plain) && !memcmp(plain,key,16));
 AppleKeyStoreUserClient client;auto a=make_create();
 client.fDevice=false;CHECK(client.keysMethod(kAKSCreateBag,&a)==kIOReturnNotPrivileged);client.fDevice=true;
 for(unsigned i=0;i<6;i++) {
  auto bad=make_create();bad.scalarInput[i]^=1;CHECK(client.keysMethod(kAKSCreateBag,&bad)==kIOReturnUnsupported);
 }
 a.scalarInputCount=3;CHECK(client.keysMethod(kAKSCreateBag,&a)==kIOReturnBadArgument);
 a=make_create();CHECK(!client.keysMethod(kAKSCreateBag,&a));uint64_t h=a.scalarOutput[0];
 CHECK(h>0 && bagFor(h) && !bagFor(0) && !bagFor(UINT64_MAX));
 AKSBagBlob blob;IOExternalMethodArguments save;save.scalarInputCount=1;save.scalarInput[0]=h;
 save.structureOutput=&blob;save.structureOutputSize=sizeof(blob)-1;
 CHECK(client.keysMethod(kAKSSaveBag,&save)==kIOReturnNoSpace);
 save.structureOutputSize=sizeof(blob);CHECK(!client.keysMethod(kAKSSaveBag,&save));
 CHECK(save.structureOutputSize==sizeof(blob));
 // Mutating every serialized byte must fail validation if structure/key material changes;
 // UUID is an identifier, not authenticated metadata, and is not claimed as such.
 for(size_t i=0;i<sizeof(blob);i++) {
  if(i>=16 && i<32)continue;
  auto corrupt=blob;((uint8_t*)&corrupt)[i]^=0x80;CHECK(bagLoad(&corrupt,sizeof(corrupt))==-1);
 }
 CHECK(bagLoad(&blob,sizeof(blob)-1)==-1);CHECK(bagLoad(&blob,sizeof(blob))==(int)h);
 IOExternalMethodArguments set;set.scalarInputCount=1;set.scalarInput[0]=h;
 CHECK(!client.keysMethod(kAKSSetSystem,&set));int system=gAKSSystem;CHECK(system!=(int)h && bagFor(0));
 CHECK(!client.keysMethod(kAKSUnloadBag,&set));CHECK(!bagFor(h) && bagFor(0));
 IOExternalMethodArguments get;get.scalarOutputCount=1;CHECK(!client.keysMethod(kAKSGetSystem,&get));
 CHECK(get.scalarOutput[0]==(uint64_t)system);
 set.scalarInput[0]=(uint64_t)system;CHECK(client.keysMethod(kAKSUnloadBag,&set)==kIOReturnNotPermitted);
 // Load through inline and OOL paths, with short reads/prepare errors rejected.
 IOExternalMethodArguments load;load.scalarOutputCount=1;load.structureInput=&blob;load.structureInputSize=sizeof(blob);
 CHECK(!client.keysMethod(kAKSLoadBag,&load));h=load.scalarOutput[0];CHECK(h!=(uint64_t)system);
 IOMemoryDescriptor desc={(uint8_t*)&blob,sizeof(blob)};load.structureInputDescriptor=&desc;
 desc.short_read=true;CHECK(client.keysMethod(kAKSLoadBag,&load)==kIOReturnBadArgument && !desc.prepared);
 desc.short_read=false;desc.fail_prepare=true;CHECK(client.keysMethod(kAKSLoadBag,&load)==kIOReturnNotReady);
 desc.fail_prepare=false;CHECK(!client.keysMethod(kAKSLoadBag,&load) && !desc.prepared);
 // Source unload cannot destroy system keys. System replacement succeeds with a full table.
 while(bagCreate(0)>=0){};CHECK(bagSlot()==-1);
 set.scalarInput[0]=h;CHECK(!client.keysMethod(kAKSSetSystem,&set));CHECK(gAKSSystem==system);
 CHECK(!client.keysMethod(kAKSUnloadBag,&set));CHECK(bagFor(0));
 // Round trips every supported size/class; deny passcode-only and wrong-class/corruption.
 for(size_t n=16;n<=64;n+=8)for(unsigned cls=1;cls<=16;cls++) {
  uint8_t raw[64],wrapped[72],decoded[64];for(size_t i=0;i<n;i++)raw[i]=i;
  IOExternalMethodArguments w;w.scalarInputCount=2;w.scalarInput[1]=cls;w.scalarOutputCount=1;
  w.structureInput=raw;w.structureInputSize=n;w.structureOutput=wrapped;w.structureOutputSize=sizeof(wrapped);
  if(cls==12){CHECK(client.keysMethod(kAKSWrapKey,&w)==kIOReturnNotPermitted);continue;}
  client.fDevice=false;CHECK(client.keysMethod(kAKSWrapKey,&w)==kIOReturnNotPrivileged);
  client.fKeychainKeys=true;CHECK(!client.keysMethod(kAKSWrapKey,&w));client.fDevice=true;client.fKeychainKeys=false;
  CHECK(w.structureOutputSize==n+8 && w.scalarOutput[0]==cls);
  w.structureInput=wrapped;w.structureInputSize=n+8;w.structureOutput=decoded;w.structureOutputSize=sizeof(decoded);
  CHECK(!client.keysMethod(kAKSUnwrapKey,&w) && !memcmp(decoded,raw,n));
  wrapped[3]^=1;CHECK(client.keysMethod(kAKSUnwrapKey,&w)==kIOReturnNotPermitted);wrapped[3]^=1;
  w.scalarInput[1]=cls==16?1:cls+1;
  CHECK(client.keysMethod(kAKSUnwrapKey,&w)==kIOReturnNotPermitted);
 }
 IOExternalMethodArguments bad;bad.scalarInputCount=2;bad.scalarInput[1]=6;
 uint8_t buffer[80]={};bad.structureInput=buffer;bad.structureOutput=buffer;bad.structureOutputSize=80;
 for(size_t n=0;n<=80;n++) {
  bad.structureInputSize=n;
  if(n<24 || n>72 || n%8)CHECK(client.keysMethod(kAKSUnwrapKey,&bad)==kIOReturnBadArgument);
 }
 CHECK(!locked);printf("%u production software-bag/selector cases passed\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='aks-bag-', dir='/tmp') as tmp:
    p = Path(tmp) / 'test.cpp'
    p.write_text(harness + enums + method + tests)
    for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']):
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-Wno-deprecated-declarations', *flags,
                        '-I' + str(root / 'drivers/iokit'), str(p), '-lcrypto', '-o', str(Path(tmp)/'test')], check=True)
        subprocess.run([str(Path(tmp)/'test')], check=True)
