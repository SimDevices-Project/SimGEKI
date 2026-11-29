"""Run with python tests/pn532_response_test.py (requires host gcc)."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "src/lib/pn532.c").read_text(encoding="utf-8")
start = source.index("static int16_t readResponse(")
parser = source[start:source.index("\n}", start) + 2]
test = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define PN532_PN532TOHOST 0xD5
#define PN532_INVALID_FRAME (-3)
#define PN532_NO_SPACE (-4)
''' + parser + r'''
int main(void) {
  uint8_t buf[255];
  /* Check every wire LEN and received length, including integer wraparound. */
  for (unsigned wire = 0; wire <= 255; wire++) {
    for (unsigned received = 0; received <= 255; received++) {
      memset(buf, 0, sizeof(buf));
      buf[2] = 0xFF;
      buf[3] = wire;
      buf[4] = (uint8_t)(-wire);
      buf[5] = 0xD5;
      buf[6] = 0x15;
      if (wire >= 2 && wire + 7 <= sizeof(buf)) buf[wire + 5] = 0x16;
      int result = readResponse(buf, received, 0x14);
      if (wire >= 2 && received >= wire + 7) {
        assert(result == (int)wire - 2);
        assert(buf[3] == wire - 2);
      } else {
        assert(result < 0);
      }
    }
  }
  uint8_t valid[] = {0, 0, 0xFF, 2, 0xFE, 0xD5, 0x15, 0x16, 0};
  assert(readResponse(valid, sizeof(valid), 0x14) == 0);
  valid[3]=2;valid[7]^=1;
  assert(readResponse(valid,sizeof(valid),0x14)<0);
  valid[3]=2;valid[7]^=1;valid[8]=1;
  assert(readResponse(valid,sizeof(valid),0x14)<0);
  return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="simgeki-pn532-test-") as directory:
    path = Path(directory)
    (path / "test.c").write_text(test, encoding="utf-8")
    subprocess.run(["gcc", "-std=c99", str(path / "test.c"),
                    "-o", str(path / "test.exe")], check=True)
    subprocess.run([str(path / "test.exe")], check=True)
print("PASS: all 65536 LEN/received-length pairs and valid response")
