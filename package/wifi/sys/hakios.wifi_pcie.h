#ifndef _SYS_LEMONADE_WIFI_H_
#define _SYS_LEMONADE_WIFI_H_
#include <stdbool.h>
#include <stdint.h>

/* Available only while the exact-platform PCIe/MHI runtime owns the device. */
void hakiospcie_wifi_init(void);
void hakiospcie_wifi_init_early(void);
void hakiospcie_wifi_stop(void);
/* Read a QMI memory request wherever the transport hands it over, before ath11k decodes it. */
void hakiospcie_note_memory_request(const uint8_t *data, unsigned size);
void hakiospcie_qmi_after_response(const uint8_t *qmi, unsigned length, unsigned node, unsigned port);
unsigned hakiospcie_wifi_driver_mode(void);
void *hakiospcie_wifi_driver_memory(unsigned long size, unsigned long long *iova);
int hakiospcie_wifi_regdb_skipped(const char *bare_name);
const uint8_t *hakiospcie_wifi_driver_file(const char *name, uint64_t *size);
void *hakiospcie_wifi_driver_bar(void);
uint32_t hakiospcie_wifi_register_read(uint32_t offset);
void hakiospcie_wifi_register_write(uint32_t offset, uint32_t value);
#endif

unsigned hakios_qmi_ee(void);
void hakios_qmi_step(int idx, int ret);
void hakios_qmi_step_dump(void);

unsigned hakios_qmi_cal_done_frames(void);
unsigned hakios_qmi_fw_ready_frames(void);
unsigned hakios_qmi_keep_pool(void);
unsigned hakios_qmi_boot2_bare(void);
unsigned hakios_qmi_off_before(void);
unsigned hakios_qmi_mission_retry(void);
unsigned hakios_qmi_ceq40(void);
unsigned hakios_qmi_tail(void);
unsigned hakios_qmi_qdss(void);
unsigned hakios_qmi_cal_file(void);
bool hakios_qdss_memory(uint64_t *address, uint32_t *size);
void hakios_qdss_request(uint32_t node, uint32_t to_port, const uint8_t *body, unsigned length);
bool hakios_qmi_mode_raw(void);
int hakios_qmi_mode_send(unsigned mode);
unsigned hakios_qmi_boot2_cal(void);
bool hakios_qmi_cal_restore(void);
bool hakios_qmi_cal_restore(void);
