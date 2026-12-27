/* SPDX-License-Identifier: MIT */
#pragma once
#include "Adreno830Stream.h"
#include "../../../../common/include/Sm8750GpuScale.h"

/* Turnip tu_clear_blit.cc r2d_setup_common, r2d_src, r2d_dst, r2d_run; fd6_view.cc fdl6_view_init.
 * A8XX register fields from Mesa a6xx.xml. One layer, single sample, UNORM8 to UNORM8. */
inline size_t adreno830Scale(const Sm8750GpuScale &r,uint64_t src,uint64_t dst,uint32_t *out,size_t capacity)
{
    Adreno830Stream s{out,capacity,0,false};
    constexpr uint32_t rgba=0x30, tiled=3u<<8|1u<<12, bgra=1u<<10; /* FMT6_8_8_8_8_UNORM, TILE6_3+FLAGS, WXYZ */
    constexpr uint32_t filter=1u<<16|1u<<20|1u<<22;             /* linear, UNK20 and UNK22 */
    constexpr uint32_t solid=1u<<7, control=A8XX_A2D_BLT_CNTL(rgba,0)&~solid;
    const auto &in=r.pixels;
    const auto target=r.output(r.outWidth,r.outHeight);
    const auto address=[&](uint64_t a) {s.word(uint32_t(a));s.word(uint32_t(a>>32));};
    const auto flags=[&](uint32_t reg,uint64_t base,const SurfacePixels &p) {
        s.type4(reg,3);
        address(p.flagsBytes?base+p.offset-p.flagsBytes:0);
        /* RB_DEPTH_FLAG_BUFFER_PITCH: pitch in 64 bytes, array pitch in 512 bytes at bit 11. */
        s.word(p.flagsBytesPerRow/64 | uint32_t(p.flagsBytes/512)<<11);
    };
    s.type7(A8XX_PM4_CP_THREAD_CONTROL,1);s.word(A8XX_CP_THREAD_SYNC|A8XX_CP_THREAD_BR);
    s.event(A8XX_EVENT_CCU_CLEAN_COLOR);
    s.event(A8XX_EVENT_CCU_INVALIDATE_COLOR);
    s.type7(A8XX_PM4_CP_WAIT_FOR_IDLE,0);
    s.reg(A8XX_RB_CCU_CACHE_CNTL,A830_RB_CCU_CACHE_CNTL_SYSMEM);
    s.reg(A8XX_RB_A2D_PIXEL_CNTL,0);
    s.reg(A8XX_TPL1_A2D_BLT_CNTL,A8XX_TPL1_A2D_BLT_CNTL_TYPE(A8XX_TEX_2D));
    s.reg(A8XX_SP_A2D_OUTPUT_INFO,A8XX_SP_A2D_OUTPUT_INFO_VALUE(0,rgba));
    s.type4(A8XX_RB_A2D_DEST_BUFFER_INFO,4);
    s.word(rgba|tiled);address(dst+target.offset);s.word(uint32_t(target.bytesPerRow/64));
    flags(A8XX_RB_A2D_DEST_FLAG_BUFFER_BASE,dst,target);
    const auto blit=[&](uint32_t mode,const Sm8750GpuScale::Box &box) {
        s.reg(A8XX_RB_A2D_BLT_CNTL,mode);s.reg(A8XX_GRAS_A2D_BLT_CNTL,mode);
        s.type4(A8XX_GRAS_A2D_DEST_TL,2);
        s.word(A8XX_REG_XY(box.x,box.y));s.word(A8XX_REG_XY(box.x+box.w-1,box.y+box.h-1));
        s.type7(A8XX_PM4_CP_WAIT_FOR_IDLE,0);
        s.type7(A8XX_PM4_CP_BLIT,1);s.word(A8XX_CP_BLIT_OP_SCALE);
        s.type7(A8XX_PM4_CP_WAIT_FOR_IDLE,0);
    };
    if(uint32_t(r.dst.w)!=r.outWidth || uint32_t(r.dst.h)!=r.outHeight) {
        s.type4(A8XX_RB_A2D_CLEAR_COLOR_DW0,4);s.word(0);s.word(0);s.word(0);s.word(0);
        blit(control|solid,{0,0,int32_t(r.outWidth),int32_t(r.outHeight)});
    }
    s.type4(A8XX_TPL1_A2D_SRC_TEXTURE_INFO,5);
    s.word(rgba|filter|(in.flagsBytes?tiled:bgra));s.word(r.width|r.height<<15);
    address(src+in.offset);s.word(uint32_t(in.bytesPerRow)<<3);
    flags(A8XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE,src,in);
    s.type4(A8XX_GRAS_A2D_SRC_XMIN,4);
    s.word(r.src.x<<8);s.word((r.src.x+r.src.w-1)<<8);
    s.word(r.src.y<<8);s.word((r.src.y+r.src.h-1)<<8);
    blit(control,r.dst);
    s.event(A8XX_EVENT_CCU_CLEAN_COLOR);
    return s.done();
}
