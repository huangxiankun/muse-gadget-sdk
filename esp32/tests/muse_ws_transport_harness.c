#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "muse_qwen_tts_fakes.h"
#include "../components/muse/muse_ws_transport.c"

struct fake_tls {
    uint8_t input[160000];
    size_t input_len, input_pos;
    size_t available; /* zero means all input is available */
    uint8_t output[2048];
    size_t output_len;
    unsigned read_calls;
    bool eof, block_write, cancelled;
};
static int64_t g_clock;
esp_err_t esp_crt_bundle_attach(void *cfg) { (void)cfg; return ESP_OK; }
int64_t esp_timer_get_time(void) { return g_clock; }
uint32_t esp_random(void) { return 0x04030201; }
void vTaskDelay(uint32_t ticks) { g_clock += (int64_t)ticks * 1000; }
ssize_t esp_tls_conn_read(esp_tls_t *tls, void *data, size_t len)
{
    ++tls->read_calls;
    size_t end = tls->available ? tls->available : tls->input_len;
    if (end > tls->input_len) end = tls->input_len;
    if (tls->input_pos == end) return tls->eof ? 0 : ESP_TLS_ERR_SSL_WANT_READ;
    size_t n = end - tls->input_pos;
    if (n > len) n = len;
    if (n > 13) n = 13; /* TLS reads need not align with a slice or header. */
    memcpy(data, tls->input + tls->input_pos, n);
    tls->input_pos += n;
    return (ssize_t)n;
}
ssize_t esp_tls_conn_write(esp_tls_t *tls, const void *data, size_t len)
{
    if (tls->block_write) return ESP_TLS_ERR_SSL_WANT_WRITE;
    if (tls->output_len + len > sizeof(tls->output)) return -1;
    memcpy(tls->output + tls->output_len, data, len);
    tls->output_len += len;
    return (ssize_t)len;
}

static void put_frame(struct fake_tls *tls, uint8_t first, const uint8_t *payload, size_t len)
{
    assert(tls->input_len + len + 10 <= sizeof(tls->input));
    tls->input[tls->input_len++] = first;
    if (len < 126) tls->input[tls->input_len++] = (uint8_t)len;
    else if (len <= UINT16_MAX) {
        tls->input[tls->input_len++] = 126;
        tls->input[tls->input_len++] = (uint8_t)(len >> 8);
        tls->input[tls->input_len++] = (uint8_t)len;
    } else {
        tls->input[tls->input_len++] = 127;
        for (unsigned i=0; i<8; ++i) tls->input[tls->input_len++] = (uint8_t)((uint64_t)len >> (56-8*i));
    }
    if (len) memcpy(tls->input + tls->input_len, payload, len);
    tls->input_len += len;
}
static int decode_output(struct fake_tls *tls, uint8_t opcode, uint8_t *payload, size_t capacity, size_t *bytes)
{
    if (tls->output_len < 6 || tls->output[0] != (uint8_t)(0x80 | opcode) || !(tls->output[1] & 0x80)) return 1;
    size_t len = tls->output[1] & 0x7f;
    if (len >= 126 || len > capacity || tls->output_len < 6+len) return 2;
    for (size_t i=0; i<len; ++i) payload[i] = tls->output[6+i] ^ tls->output[2+(i&3)];
    *bytes = len;
    return 0;
}
static bool cancel_rx(void *context) { return ((struct fake_tls *)context)->cancelled; }
static ssize_t recv_slice(struct fake_tls *tls, muse_ws_rx_t *rx, uint8_t *out, size_t cap, muse_ws_slice_t *slice)
{
    return muse_ws_recv_slice(tls, rx, out, cap, false, g_clock+1000000, slice);
}

static int case_frames(void)
{
    struct fake_tls tls = {0};
    const uint8_t binary[] = {'a','b','c'};
    put_frame(&tls, 0x82, binary, sizeof(binary));
    muse_ws_frame_t frame = {0};
    uint8_t payload[128];
    ssize_t n = muse_ws_recv_frame(&tls, payload, sizeof(payload), true, g_clock+1000000, &frame);
    if (n!=3 || frame.opcode!=MUSE_WS_BINARY || !frame.fin || memcmp(payload,binary,3)) return 1;
    memset(&tls,0,sizeof(tls));
    const uint8_t ping[] = {'p'};
    put_frame(&tls,0x89,ping,sizeof(ping));
    n=muse_ws_recv_frame(&tls,payload,sizeof(payload),true,g_clock+1000000,&frame);
    if(n!=MUSE_WS_CONTROL) return 2;
    size_t bytes=0;
    if(decode_output(&tls,MUSE_WS_PONG,payload,sizeof(payload),&bytes) || bytes!=1 || payload[0]!='p') return 3;
    memset(&tls,0,sizeof(tls));
    if(!muse_ws_send_text(&tls,"hi",2,g_clock+1000000)) return 4;
    if(decode_output(&tls,MUSE_WS_TEXT,payload,sizeof(payload),&bytes) || bytes!=2 || memcmp(payload,"hi",2)) return 5;
    return 0;
}
static int case_invalid_controls(void)
{
    struct fake_tls tls={0};
    const uint8_t payload[]={'x'};
    muse_ws_frame_t frame={0};
    uint8_t out[8];
    put_frame(&tls,0x89,payload,1);
    if(muse_ws_recv_frame(&tls,out,sizeof(out),true,g_clock+1000000,&frame)!=MUSE_WS_CONTROL) return 1;
    memset(&tls,0,sizeof(tls)); put_frame(&tls,0x09,payload,1);
    if(muse_ws_recv_frame(&tls,out,sizeof(out),true,g_clock+1000000,&frame)!=-1) return 2;
    memset(&tls,0,sizeof(tls)); put_frame(&tls,0xc2,payload,1);
    return muse_ws_recv_frame(&tls,out,sizeof(out),true,g_clock+1000000,&frame)==-1 ? 0:3;
}
static int case_oversize(void)
{
    struct fake_tls tls={0};
    tls.input[0]=0x82; tls.input[1]=126; tls.input[2]=1; tls.input[3]=0; tls.input_len=4;
    muse_ws_frame_t frame={0}; uint8_t out[32];
    return muse_ws_recv_frame(&tls,out,sizeof(out),true,g_clock+1000000,&frame)==-1 ? 0:1;
}
static int case_large_slices(void)
{
    static const size_t lengths[]={0,1,125,126,65535,65536,70001};
    uint8_t data[70001];
    for(size_t i=0;i<sizeof(data);++i) data[i]=(uint8_t)(i*7);
    for(unsigned test=0;test<sizeof(lengths)/sizeof(lengths[0]);++test) {
        struct fake_tls tls={0}; muse_ws_rx_t rx={0}; muse_ws_slice_t slice;
        size_t length=lengths[test],total=0; bool first=true,done=false;
        put_frame(&tls,0x82,data,length);
        while(!done) {
            uint8_t out[31]; ssize_t n=recv_slice(&tls,&rx,out,sizeof(out),&slice);
            if(n<0 || (size_t)n>sizeof(out) || slice.opcode!=MUSE_WS_BINARY ||
               slice.message_opcode!=MUSE_WS_BINARY || !slice.fin || slice.frame_start!=first) return 1;
            if(total+(size_t)n>length || memcmp(out,data+total,(size_t)n)) return 2;
            total+=(size_t)n; first=false; done=slice.frame_complete;
            if(slice.message_complete!=done || (length>sizeof(out) && total==0)) return 3;
        }
        if(total!=length || tls.input_pos!=tls.input_len) return 4;
        uint8_t out[1];
        if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=MUSE_WS_NO_DATA) return 5;
    }
    return 0;
}
static int case_fragmentation(void)
{
    struct fake_tls tls={0}; muse_ws_rx_t rx={0}; muse_ws_slice_t slice;
    uint8_t data[70000],ping[125],out[17];
    memset(data,'t',sizeof(data)); memset(ping,'p',sizeof(ping));
    put_frame(&tls,0x01,data,300);
    put_frame(&tls,0x89,ping,sizeof(ping));
    put_frame(&tls,0x80,data,sizeof(data));
    put_frame(&tls,0x82,NULL,0); /* empty data is a successful slice, NOT EOF */
    put_frame(&tls,0x8a,NULL,0);
    put_frame(&tls,0x82,(const uint8_t *)"end",3);
    size_t total=0; unsigned controls=0,completed=0,empty=0;
    while(tls.input_pos<tls.input_len) {
        ssize_t n=recv_slice(&tls,&rx,out,sizeof(out),&slice);
        if(n==MUSE_WS_CONTROL) { ++controls; continue; }
        if(n<0) return 1;
        if(slice.message_opcode==MUSE_WS_TEXT) {
            for(ssize_t i=0;i<n;++i) if(out[i]!='t') return 2;
            total+=(size_t)n;
            if(slice.message_complete) ++completed;
            if(slice.opcode==MUSE_WS_TEXT && slice.fin) return 3;
        } else {
            if(!n) { ++empty; if(!slice.frame_complete || !slice.message_complete) return 4; }
            else if(n!=3 || memcmp(out,"end",3)) return 5;
        }
    }
    if(total!=70300 || controls!=2 || completed!=1 || empty!=1) return 6;
    uint8_t echoed[125]; size_t bytes;
    if(decode_output(&tls,MUSE_WS_PONG,echoed,sizeof(echoed),&bytes) || bytes!=125 || memcmp(echoed,ping,125)) return 7;
    put_frame(&tls,0x88,NULL,0);
    return recv_slice(&tls,&rx,out,sizeof(out),&slice)==MUSE_WS_CLOSED ? 0:8;
}
static int case_partial_reads(void)
{
    struct fake_tls tls={0}; muse_ws_rx_t rx={0}; muse_ws_slice_t slice; uint8_t out[31];
    uint8_t data[130]; memset(data,42,sizeof(data)); put_frame(&tls,0x82,data,sizeof(data));
    for(size_t available=1;available<4;++available) {
        tls.available=available;
        if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=MUSE_WS_NO_DATA || rx.header_have!=available) return 1;
    }
    tls.available=9;
    if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=5 || !slice.frame_start || slice.frame_complete) return 2;
    if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=MUSE_WS_NO_DATA) return 3;
    tls.available=0;
    size_t total=5;
    do {
        ssize_t n=recv_slice(&tls,&rx,out,sizeof(out),&slice);
        if(n<=0 || slice.frame_start) return 4;
        for(ssize_t i=0;i<n;++i) if(out[i]!=42) return 5;
        total+=(size_t)n;
    } while(!slice.frame_complete);
    if(total!=130) return 6;
    /* Partial extended 64-bit length; preserve all 8 extension bytes. */
    memset(&tls,0,sizeof(tls)); memset(&rx,0,sizeof(rx));
    uint8_t header[]={0x82,127,0,0,0,1,0,0,0,7};
    memcpy(tls.input,header,sizeof(header)); tls.input_len=sizeof(header);
    for(size_t available=1;available<=sizeof(header);++available) {
        tls.available=available;
        if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=MUSE_WS_NO_DATA) return 7;
    }
    if(rx.remaining!=UINT64_C(0x100000007) || !rx.active) return 8;
    /* Control payloads also survive a short read without caller storage. */
    memset(&tls,0,sizeof(tls)); memset(&rx,0,sizeof(rx)); put_frame(&tls,0x89,data,125);
    tls.available=10;
    if(recv_slice(&tls,&rx,out,1,&slice)!=MUSE_WS_NO_DATA || rx.control_have!=8) return 9;
    tls.available=0;
    return recv_slice(&tls,&rx,out,1,&slice)==MUSE_WS_CONTROL ? 0:10;
}
static int case_invalid_slices(void)
{
    static const uint8_t bad[][10]={
        {0xc2,0}, {0x82,0x80}, {0x83,0}, {0x8b,0}, {0x09,0}, {0x88,1},
        {0x89,126,0,126}, {0x82,126,0,125},
        {0x82,127,0,0,0,0,0,0,255,255}, {0x82,127,128,0,0,0,0,1,0,0}, {0x80,0}
    };
    for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);++i) {
        struct fake_tls tls={0}; muse_ws_rx_t rx={0}; muse_ws_slice_t slice; uint8_t out[7];
        memcpy(tls.input,bad[i],sizeof(bad[i])); tls.input_len=sizeof(bad[i]);
        if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=-1 || !rx.failed) return 1;
    }
    struct fake_tls tls={0}; muse_ws_rx_t rx={0}; muse_ws_slice_t slice; uint8_t out[7];
    put_frame(&tls,0x01,NULL,0); put_frame(&tls,0x82,NULL,0);
    if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=0) return 2;
    if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=-1) return 3;
    memset(&tls,0,sizeof(tls)); memset(&rx,0,sizeof(rx));
    put_frame(&tls,0x81,NULL,0); put_frame(&tls,0x80,NULL,0);
    if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=0 || recv_slice(&tls,&rx,out,sizeof(out),&slice)!=-1) return 4;
    return 0;
}
static int case_deadline_cancel(void)
{
    struct fake_tls tls={0}; muse_ws_rx_t rx={0}; muse_ws_slice_t slice; uint8_t out[8];
    tls.input[0]=0x82; tls.input_len=1;
    if(muse_ws_recv_slice(&tls,&rx,out,sizeof(out),false,10000,&slice)!=MUSE_WS_NO_DATA) return 1;
    g_clock=10001;
    if(muse_ws_recv_slice(&tls,&rx,out,sizeof(out),false,1000000000,&slice)!=-1) return 2;
    memset(&rx,0,sizeof(rx)); rx.cancel=cancel_rx; rx.cancel_context=&tls;
    tls.input_pos=0; tls.cancelled=true;
    if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=MUSE_WS_CANCELLED) return 3;
    memset(&rx,0,sizeof(rx)); memset(&tls,0,sizeof(tls)); tls.eof=true;
    if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=MUSE_WS_EOF) return 4;
    memset(&rx,0,sizeof(rx)); tls.input[0]=0x82; tls.input_len=1;
    if(recv_slice(&tls,&rx,out,sizeof(out),&slice)!=-1) return 5;
    memset(&tls,0,sizeof(tls)); tls.block_write=true;
    int64_t start=g_clock;
    if(muse_ws_send_text(&tls,"x",1,start+20000) || g_clock-start!=20000) return 6;
    memset(&rx,0,sizeof(rx)); tls.block_write=false; tls.eof=false; tls.input_len=0;
    start=g_clock;
    if(muse_ws_recv_slice(&tls,&rx,out,sizeof(out),true,start+20000,&slice)!=-1 || g_clock-start!=20000) return 7;
    return 0;
}
int main(int argc,char **argv)
{
    if(argc!=2) return 99;
    if(!strcmp(argv[1],"frames")) return case_frames();
    if(!strcmp(argv[1],"invalid-controls")) return case_invalid_controls();
    if(!strcmp(argv[1],"oversize")) return case_oversize();
    if(!strcmp(argv[1],"large-slices")) return case_large_slices();
    if(!strcmp(argv[1],"fragmentation")) return case_fragmentation();
    if(!strcmp(argv[1],"partial-reads")) return case_partial_reads();
    if(!strcmp(argv[1],"invalid-slices")) return case_invalid_slices();
    if(!strcmp(argv[1],"deadline-cancel")) return case_deadline_cancel();
    return 98;
}
