"""Exercise production slot-save/switch functions with mocked persistence."""
import pathlib
import re
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
SOURCE = ROOT / "application/src/rfid/nfctag/tag_emulation.c"


def function(name):
    source = SOURCE.read_text()
    match = re.search(r"(?:static )?bool\s+" + name + r"\s*\([^)]*\)\s*\{", source)
    if not match:
        raise AssertionError(f"missing production function: {name}")
    start = match.start()
    brace = source.index("{", match.start())
    depth = 0
    for end in range(brace, len(source)):
        depth += source[end] == "{"
        depth -= source[end] == "}"
        if depth == 0:
            return source[start:end + 1]
    raise AssertionError(f"unterminated production function: {name}")


class SlotSaveFailureTest(unittest.TestCase):
    def test_failed_save_preserves_crc_and_blocks_switch_until_retry(self):
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define TAG_TYPE_UNDEFINED 0
#define TAG_SENSE_HF 1
#define TAG_SENSE_LF 2
#define TAG_SENSE_NO 0
#define TAG_MAX_SLOT_NUM 8
#define NRF_LOG_INFO(...) ((void)0)
#define NRF_LOG_ERROR(...) ((void)0)
typedef int tag_specific_type_t;
typedef int tag_sense_type_t;
typedef struct tag_data_buffer { uint16_t length; uint8_t *buffer; uint16_t *crc; } tag_data_buffer_t;
typedef int (*tag_datas_savecb_t)(tag_specific_type_t, tag_data_buffer_t *);
typedef struct { uint16_t id, key; } fds_slot_record_map_t;
typedef struct { tag_specific_type_t tag_hf, tag_lf; } slot_t;
static struct { uint8_t active_slot; slot_t slots[8]; } slotConfig;
static uint8_t bytes[8] = {1, 2, 3};
static uint16_t stored_crc = 0x1234;
static tag_data_buffer_t buffer = {sizeof bytes, bytes, &stored_crc};
static int writes, fail_write, stops, starts, loads, set_calls;
static bool g_is_tag_emulating;
static uint16_t crc_for(const uint8_t *data, int len) {
    uint16_t crc = 0;
    for (int i = 0; i < len; ++i) crc = (uint16_t)(crc * 33 + data[i]);
    return crc;
}
void calc_14a_crc_lut(const uint8_t *p, int n, uint8_t *out) {
    uint16_t crc = crc_for(p, n); memcpy(out, &crc, sizeof crc);
}
tag_data_buffer_t *get_buffer_by_tag_type(tag_specific_type_t t) { return t ? &buffer : 0; }
int save_callback(tag_specific_type_t t, tag_data_buffer_t *b) {
    (void)t; (void)b; return 3;
}
tag_datas_savecb_t get_data_savecb_from_tag_type(tag_specific_type_t t) { return t ? save_callback : 0; }
tag_sense_type_t get_sense_type_from_tag_type(tag_specific_type_t t) { (void)t; return TAG_SENSE_HF; }
void get_fds_map_by_slot_sense_type_for_dump(uint8_t s, tag_sense_type_t t, fds_slot_record_map_t *m) {
    m->id = s; m->key = t;
}
bool fds_write_sync(uint16_t id, uint16_t key, int len, uint8_t *data) {
    (void)id; (void)key; (void)len; (void)data; ++writes;
    return !fail_write;
}
void tag_emulation_sense_end(void) { ++stops; }
void tag_emulation_sense_run(void) { ++starts; }
void tag_emulation_set_slot(uint8_t i) { slotConfig.active_slot = i; ++set_calls; }
uint8_t tag_emulation_get_slot(void) { return slotConfig.active_slot; }
void tag_emulation_load_data(void) { ++loads; }
'''
        code = harness + "\n" + function("save_data_by_tag_type") + "\n" + function("tag_emulation_save_data") + "\n" + function("tag_emulation_change_slot") + r'''
int main(void) {
    slotConfig.active_slot = 2;
    slotConfig.slots[2].tag_hf = 1;
    bytes[0] = 9;
    uint16_t original_crc = stored_crc;
    fail_write = 1;
    assert(!tag_emulation_change_slot(3, true));
    assert(stored_crc == original_crc && slotConfig.active_slot == 2);
    assert(writes == 1 && stops == 1 && starts == 1 && set_calls == 0 && loads == 0);
    fail_write = 0;
    assert(tag_emulation_change_slot(3, true));
    assert(writes == 2 && stored_crc == crc_for(bytes, 3));
    assert(slotConfig.active_slot == 3 && stops == 2 && starts == 2);
    assert(set_calls == 1 && loads == 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            c_file = pathlib.Path(directory) / "test.c"
            binary = pathlib.Path(directory) / "test"
            c_file.write_text(code)
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(c_file), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
