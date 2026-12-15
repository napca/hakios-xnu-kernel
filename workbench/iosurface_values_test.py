#!/usr/bin/env python3
"""Exercise production IOSurface property methods with mocked IOKit storage."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root/'drivers/iokit/MiniIOSurface.cpp').read_text()
names = ['MiniIOSurface::updateValuesState', 'returnSeed',
         'IOSurfaceRootUserClient::methodSetValue',
         'IOSurfaceRootUserClient::methodRemoveValue',
         'IOSurfaceRootUserClient::methodCopyValue']
functions = []
for name in names:
    functions.append(re.search(r'(?:void|static IOReturn|IOReturn)\n'+re.escape(name)+r'\([\s\S]*?^}', source, re.M)[0])
assert 'VALUE_HEADER' not in source
assert 'gSurfaceValueHeader = legacyValues == 1 ? 8 : 12;' in source
prefix = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <map>
#include <string>
#include <vector>
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnNotFound,
       kIOReturnNoMemory, kIOReturnNoSpace };
static uint32_t gSurfaceValueHeader=12;
static int gSurfaceLock;
static void IOLockLock(int) {}
static void IOLockUnlock(int) {}
struct OSSerialize;
struct OSObject { virtual ~OSObject()=default; virtual void release() {}
 virtual bool serialize(OSSerialize *); };
struct OSSerialize: OSObject {
 std::vector<uint8_t> bytes;
 static OSSerialize *binaryWithCapacity(unsigned) { return new OSSerialize; }
 unsigned getLength() { return bytes.size(); }
 const void *text() { return bytes.data(); }
 void release() override { delete this; }
};
bool OSObject::serialize(OSSerialize *s) { s->bytes={0xd3,0,0,0,0xab,0xcd,0,0}; return true; }
struct OSString: OSObject { std::string key; explicit OSString(const char *s):key(s) {} };
struct OSDictionary: OSObject {
 std::map<std::string,OSObject *> entries;
 unsigned getCount() { return entries.size(); }
 void setObject(OSString *k,OSObject *v) { entries[k->key]=v; }
 void merge(OSDictionary *other) { for(auto &p:other->entries) entries[p.first]=p.second; }
 OSObject *getObject(const char *k) { auto i=entries.find(k);return i==entries.end()?nullptr:i->second; }
 void removeObject(const char *k) { entries.erase(k); }
 void flushCollection() { entries.clear(); }
};
struct OSArray: OSObject { std::vector<OSObject *> items;
 OSObject *getObject(unsigned n) { return n<items.size()?items[n]:nullptr; }
 unsigned getCount() { return items.size(); }
};
#define OSDynamicCast(t,p) dynamic_cast<t *>(p)
#define OSSafeReleaseNULL(p) do { if(p) (p)->release();(p)=nullptr; } while(0)
static OSArray *request;
static OSObject *unserialize(const uint8_t *p,size_t size) {
 const uint8_t expected[]={0xd3,0,0,0};
 return size==4 && !memcmp(p,expected,4)?request:nullptr;
}
struct IOMemoryDescriptor {
 std::vector<uint8_t> bytes;
 explicit IOMemoryDescriptor(size_t n):bytes(n,0xef) {}
 size_t getLength() { return bytes.size(); }
 int prepare() { return kIOReturnSuccess; }
 size_t writeBytes(size_t at,const void *src,size_t n) {
  assert(at<=bytes.size() && n<=bytes.size()-at);memcpy(bytes.data()+at,src,n);return n;
 }
 void complete() {}
};
struct IOExternalMethodArguments {
 void *structureOutput=nullptr;
 size_t structureOutputSize=0;
 IOMemoryDescriptor *structureOutputDescriptor=nullptr;
 size_t structureOutputDescriptorSize=0;
};
struct minisurf_shared { uint32_t valuesSeed=0,valuesSize=0; };
struct MiniIOSurface {
 OSDictionary *values;
 minisurf_shared state;
 minisurf_shared *shared() { return &state; }
 void updateValuesState();
};
struct minisurf_client_ref { MiniIOSurface *surface; };
static minisurf_client_ref *current;
struct IOSurfaceRootUserClient {
 minisurf_client_ref *findRef(uint32_t id,bool) { return id==42?current:nullptr; }
 IOReturn methodSetValue(IOExternalMethodArguments *,const uint8_t *,size_t);
 IOReturn methodRemoveValue(IOExternalMethodArguments *,const uint8_t *,size_t);
 IOReturn methodCopyValue(IOExternalMethodArguments *,const uint8_t *,size_t);
};
'''
tests = r'''
int main() {
 unsigned cases=0;
 for(uint32_t header:{8u,12u}) {
  gSurfaceValueHeader=header;
  OSDictionary values;MiniIOSurface surface{&values,{}};
  minisurf_client_ref ref{&surface};current=&ref;IOSurfaceRootUserClient client;
  OSObject value;OSString key("property");OSArray array;
  array.items={&value,&key};request=&array;
  std::vector<uint8_t> set(header+4,0xa5);set[0]=42;set[1]=set[2]=set[3]=0;
  const uint8_t encoded[]={0xd3,0,0,0};memcpy(set.data()+header,encoded,4);
  uint32_t seed=0;IOExternalMethodArguments args;
  args.structureOutput=&seed;args.structureOutputSize=4;
  assert(client.methodSetValue(&args,set.data(),set.size())==kIOReturnSuccess);cases++;
  assert(seed==3 && values.getObject("property")==&value);cases++;
  assert(surface.state.valuesSize==header+8);cases++;
  std::vector<uint8_t> query(header+9,0xa5);memcpy(query.data(),set.data(),4);
  memcpy(query.data()+header,"property",9);
  for(bool descriptor:{false,true}) {
   uint8_t output[32];memset(output,0xef,sizeof(output));IOMemoryDescriptor memory(32);
   args={};args.structureOutput=output;args.structureOutputSize=sizeof(output);
   if(descriptor) args.structureOutputDescriptor=&memory;
   assert(client.methodCopyValue(&args,query.data(),query.size())==kIOReturnSuccess);cases++;
   const uint8_t *reply=descriptor?memory.bytes.data():output;
   uint32_t got;memcpy(&got,reply+4,4);assert(got==3);cases++;
   assert(!memcmp(reply+header,encoded,4));cases++;
   assert((descriptor?args.structureOutputDescriptorSize:args.structureOutputSize)==header+8);cases++;
   assert(reply[header+8]==0xef);cases++;
   args.structureOutputSize=header+7;args.structureOutputDescriptor=nullptr;
   assert(client.methodCopyValue(&args,query.data(),query.size())==kIOReturnNoSpace);cases++;
  }
  for(size_t n=0;n<header+4;n++) {
   assert(client.methodSetValue(&args,set.data(),n)==kIOReturnBadArgument);cases++;
  }
  for(size_t n=0;n<header+1;n++) {
   assert(client.methodCopyValue(&args,query.data(),n)==kIOReturnBadArgument);cases++;
   assert(client.methodRemoveValue(&args,query.data(),n)==kIOReturnBadArgument);cases++;
  }
  query.back()='x';
  assert(client.methodCopyValue(&args,query.data(),query.size())==kIOReturnBadArgument);cases++;
  assert(client.methodRemoveValue(&args,query.data(),query.size())==kIOReturnBadArgument);cases++;
  query.back()=0;args.structureOutput=&seed;args.structureOutputSize=4;
  assert(client.methodRemoveValue(&args,query.data(),query.size())==kIOReturnSuccess);cases++;
  assert(!values.getCount() && !surface.state.valuesSize && seed==5);cases++;
  set[0]=99;
  assert(client.methodSetValue(&args,set.data(),set.size())==kIOReturnNotFound);cases++;
  query[0]=99;
  assert(client.methodCopyValue(&args,query.data(),query.size())==kIOReturnNotFound);cases++;
  assert(client.methodRemoveValue(&args,query.data(),query.size())==kIOReturnNotFound);cases++;
 }
 printf("%u production IOSurface property ABI cases passed\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='iosurface-values-', dir='/tmp') as tmp:
    path = Path(tmp)/'test.cpp'
    path.write_text(prefix+'\n'.join(functions)+tests)
    for flags in ([], ['-fsanitize=address,undefined','-fno-omit-frame-pointer']):
        subprocess.run(['clang++','-std=c++17','-Wall','-Wextra','-Werror',*flags,str(path),'-o',str(Path(tmp)/'test')],check=True)
        subprocess.run([str(Path(tmp)/'test')],check=True)
