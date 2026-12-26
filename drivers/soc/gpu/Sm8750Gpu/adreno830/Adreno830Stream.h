/* SPDX-License-Identifier: MIT */
#pragma once
#include "A830Regs.h"
#include "AdrenoPM4.h"

/* A tiny PM4 writer over a caller buffer: any packet that does not fit makes the whole stream empty (0 words). */
struct Adreno830Stream {
    uint32_t *out;size_t capacity,count;bool bad;
    bool room(size_t n) {if(bad || count+n>capacity) {bad=true;return false;}return true;}
    void type7(uint32_t opcode,uint32_t payload)
    {
        uint32_t header=0;
        if(AdrenoPM4Type7(opcode,payload,&header)!=AdrenoPM4Success) {bad=true;return;}
        if(room(1))out[count++]=header;
    }
    void type4(uint32_t reg,uint32_t payload)
    {
        uint32_t header=0;
        if(AdrenoPM4Type4(reg,payload,&header)!=AdrenoPM4Success) {bad=true;return;}
        if(room(1))out[count++]=header;
    }
    void word(uint32_t value) {if(room(1))out[count++]=value;}
    void reg(uint32_t reg,uint32_t value) {type4(reg,1);word(value);}
    void event(uint32_t event) {type7(A8XX_PM4_CP_EVENT_WRITE7,1);word(event);}
    size_t done() const {return bad?0:count;}
};
