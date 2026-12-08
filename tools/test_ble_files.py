"""Compile the production SD-side BLE handler against a temporary host directory."""
from pathlib import Path
import subprocess
import struct

root = Path(__file__).resolve().parents[1]
out = root / "build" / "ble-file-test"
(out / "sd").mkdir(parents=True, exist_ok=True)
app = (root / "main" / "OpenMic.c").read_text(encoding="utf-8")
names = app[app.index("static int\nwav_name_ok ("):app.index("static void\nweb_size (")]
handler = app[app.index("static void\nble_file_poll ("):app.index("typedef struct\n{\n   char *name;")]
header = b"RIFF" + struct.pack("<I", 1192) + b"WAVE" + bytes(32)
data = header + bytes(i % 256 for i in range(1156))
for name in ("0001-.WAV", "0002-.WAV", "0003-.BAD"):
    (out / "sd" / name).write_bytes(data)
fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#define OPENMIC_FILE_REQUEST_MAX 87
#define OPENMIC_FILE_RESPONSE_MAX 495
#define MIC_RECORD 1
static const char sd_dir[] = "sd";
static struct { int micon, sdmount, sdpresent; } b;
static int mic_mode, rec_seg, idle;
static FILE *sdfile;
static uint8_t request[87], response[495];
static size_t request_len, response_len;
static bool openmic_ble_file_request(uint8_t *r, size_t *n) {
  *n=request_len; memcpy(r, request, *n); request_len=0; return *n != 0;
}
static void openmic_ble_file_response(const uint8_t *r, size_t n) {
  memcpy(response,r,n); response_len=n;
}
/* PRODUCTION */
static uint32_t number(int offset) {
  return (uint32_t)response[offset] | ((uint32_t)response[offset+1]<<8) |
    ((uint32_t)response[offset+2]<<16) | ((uint32_t)response[offset+3]<<24);
}
static void call(int op, uint32_t offset, const char *name) {
  memset(request,0,sizeof request); request[0]=op; request[1]=123; request[2]=45;
  for(int i=0;i<4;i++) request[3+i]=offset>>(8*i);
  request_len=7+strlen(name); memcpy(request+7,name,strlen(name));
  ble_file_poll(); assert(response[1]==123 && response[2]==45);
}
int main(void) {
  b.sdmount=b.sdpresent=1;
  call(1,0,""); assert(!response[0]); assert(number(7)==1200);
  assert(response_len==24 && !memcmp(response+15,"0001-.WAV",9));
  call(1,0,"0001-.WAV"); assert(!response[0] && !memcmp(response+15,"0002-.WAV",9));
  call(1,0,"0002-.WAV"); assert(response[0]==1); /* BAD excluded */
  call(2,0,"0001-.WAV"); assert(!response[0] && response_len==495 && number(3)==0);
  assert(!memcmp(response+15,"RIFF",4));
  call(2,480,"0001-.WAV"); assert(!response[0] && number(3)==480 && response_len==495);
  for(int i=0;i<480;i++) assert(response[15+i]==(uint8_t)(480+i-44));
  call(2,960,"0001-.WAV"); assert(!response[0] && response_len==255);
  call(2,1200,"0001-.WAV"); assert(!response[0] && response_len==15);
  call(2,1201,"0001-.WAV"); assert(response[0]==5);
  call(2,0,"0001-../../file.WAV"); assert(response[0]==5);
  call(2,0,"0009-.WAV"); assert(response[0]==4);
  b.micon=1; call(2,0,"0001-.WAV"); assert(response[0]==2); b.micon=0;
  mic_mode=MIC_RECORD; call(1,0,""); assert(response[0]==2); mic_mode=0;
  rec_seg=1; call(2,0,"0001-.WAV"); assert(response[0]==2); rec_seg=0;
  sdfile=(FILE*)1; call(2,0,"0001-.WAV"); assert(response[0]==2); sdfile=NULL;
  b.sdmount=0; call(1,0,""); assert(response[0]==3); b.sdmount=1;
  call(2,44,"0001-.WAV"); assert(!response[0]);
  FILE *packet=fopen("packet.bin","wb"); fwrite(response,1,response_len,packet); fclose(packet);
  puts("PASS: list, cursor, chunks, resume offsets, EOF, traversal, missing SD, recording/finalizing guards");
}
'''
(out / "test.c").write_text(fixture.replace("/* PRODUCTION */", names + handler), encoding="utf-8")
subprocess.run(["gcc", "-std=gnu11", "-Wall", str(out / "test.c"), "-o", str(out / "test.exe")], check=True)
subprocess.run([str(out / "test.exe")], cwd=out, check=True)
import zlib
packet = (out / "packet.bin").read_bytes()
assert struct.unpack_from("<I", packet, 11)[0] == zlib.crc32(packet[15:])
print("PASS: production CRC32 matches standard CRC32")
