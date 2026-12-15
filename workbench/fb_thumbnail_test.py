#!/usr/bin/env python3
"""Production thumbnail sampling, RGB channel order and strict allocation bounds."""
from pathlib import Path
import subprocess
import tempfile

root=Path(__file__).resolve().parents[1]
harness=r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <vector>
#include "MiniFBThumbnail.h"
int main() {
 unsigned cases=0;
 char out[193];
 for(uint32_t w:{1u,7u,96u,1080u}) for(uint32_t h:{1u,11u,200u,2246u}) {
  uint32_t stride=w*4+16;
  std::vector<uint8_t> pixels((size_t)stride*h,0xfd);
  for(uint32_t y=0;y<h;y++) for(uint32_t x=0;x<w;x++) {
   size_t at=(size_t)y*stride+x*4;
   pixels[at]=x%256;pixels[at+1]=y%256;pixels[at+2]=(x+y)%256;pixels[at+3]=255;
  }
  for(uint32_t y=0;y<200;y++) {
   assert(MiniFBThumbnailRow(pixels.data(),pixels.size(),w,h,stride,y,out,sizeof(out)));
   assert(out[192]==0);
   for(uint32_t x=0;x<96;x++) {
    unsigned value;assert(sscanf(out+x*2,"%2x",&value)==1);
    unsigned sx=x*w/96,sy=y*h/200;
    assert(value==((((sx+sy)%256)&224)|(((sy%256)>>3)&28)|((sx%256)>>6)));
   }
   cases++;
  }
  auto valid=[&](const uint8_t *p,uint64_t n,uint32_t width,uint32_t height,uint32_t s,uint32_t row,uint32_t cap) {
   cases++;return MiniFBThumbnailRow(p,n,width,height,s,row,out,cap);
  };
  assert(!valid(nullptr,pixels.size(),w,h,stride,0,193));
  assert(!valid(pixels.data(),pixels.size(),0,h,stride,0,193));
  assert(!valid(pixels.data(),pixels.size(),w,0,stride,0,193));
  assert(!valid(pixels.data(),pixels.size(),8193,h,stride,0,193));
  assert(!valid(pixels.data(),pixels.size(),w,8193,stride,0,193));
  assert(!valid(pixels.data(),pixels.size(),w,h,w*4-1,0,193));
  assert(!valid(pixels.data(),pixels.size(),w,h,stride,200,193));
  assert(!valid(pixels.data(),pixels.size(),w,h,stride,0,192));
  assert(!valid(pixels.data(),(uint64_t)(h-1)*stride+w*4-1,w,h,stride,0,193));
 }
 printf("%u production frame-thumbnail sampling/bounds cases passed\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='fb-thumbnail-',dir='/tmp') as tmp:
    path=Path(tmp)/'test.cpp'
    path.write_text(harness)
    for flags in ([],['-fsanitize=address,undefined','-fno-omit-frame-pointer']):
        subprocess.run(['clang++','-std=c++17','-Wall','-Wextra','-Werror',*flags,'-I'+str(root/'drivers/iokit'),str(path),'-o',str(Path(tmp)/'test')],check=True)
        subprocess.run([str(Path(tmp)/'test')],check=True)
