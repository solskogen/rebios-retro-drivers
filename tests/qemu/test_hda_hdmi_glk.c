/*
 * test_hda_hdmi_glk.c - Bare-metal test of common/hwcore/hda_core.c against the exact
 * Radxa X2L dual-codec HDA topology (/proc/asound/card0/codec#{0,2}):
 *   - CAD 0: Realtek ALC269VC (0x10EC0269) analog HP(0x15) + SPK(0x14) + MIC(0x18)
 *   - CAD 2: Intel Geminilake HDMI (0x8086280D):
 *       Converters 0x02, 0x03, 0x04
 *       Pin Complexes 0x05, 0x06, 0x07
 *       Vendor NID 0x0B (verb 0x781 unlocks hidden pins/connections)
 */
#include "libk.h"
#include "hda_core.h"

#define MOCK_MMIO_SIZE  0x400u
#define MAX_MOCK_NIDS   0x30u

static uint8_t  g_mmio_buf[MOCK_MMIO_SIZE];
static hda_dev_t g_hda;

static uint16_t g_corb_rp = 0;
static uint16_t g_rirb_wp = 0;

static uint8_t  g_alc_out_l[MAX_MOCK_NIDS];
static uint8_t  g_alc_out_r[MAX_MOCK_NIDS];
static uint8_t  g_hdmi_vendor_reg = 0u;
static uint8_t  g_hdmi_pinctl[MAX_MOCK_NIDS];
static uint8_t  g_hdmi_stream[MAX_MOCK_NIDS];
static uint16_t g_hdmi_fmt[MAX_MOCK_NIDS];
static uint8_t  g_hdmi_digi1[MAX_MOCK_NIDS];
static uint8_t  g_hdmi_dip_xmit[MAX_MOCK_NIDS];

static inline uint8_t  m_r8 (uint32_t o) { return g_mmio_buf[o]; }
static inline uint16_t m_r16(uint32_t o) { return *(volatile uint16_t *)(g_mmio_buf + o); }
static inline uint32_t m_r32(uint32_t o) { return *(volatile uint32_t *)(g_mmio_buf + o); }
static inline void m_w8 (uint32_t o, uint8_t  v) { g_mmio_buf[o] = v; }
static inline void m_w16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(g_mmio_buf + o) = v; }
static inline void m_w32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(g_mmio_buf + o) = v; }

static void rirb_push(uint32_t resp, uint32_t ex) {
    if (!g_hda.rirb || g_hda.rirb_size == 0u) return;
    g_rirb_wp = (uint16_t)((g_rirb_wp + 1u) & (g_hda.rirb_size - 1u));
    g_hda.rirb[(uint32_t)g_rirb_wp * 2u]      = resp;
    g_hda.rirb[(uint32_t)g_rirb_wp * 2u + 1u] = ex;
    m_w16(HDA_REG_RIRBWP, g_rirb_wp);
    if (m_r8(HDA_REG_RIRBCTL) & HDA_RIRBCTL_IRQ_EN) {
        m_w8(HDA_REG_RIRBSTS, (uint8_t)(m_r8(HDA_REG_RIRBSTS) | HDA_RIRBSTS_IRQ));
    }
}

static uint32_t alc269_verb(uint8_t nid, uint16_t verb, uint16_t param) {
    if (nid >= MAX_MOCK_NIDS) return 0u;
    if (verb == HDA_VERB4_SET_AMP_GAIN_MUTE) {
        uint8_t val = (uint8_t)(param & 0xFFu);
        if (param & HDA_AMP_SET_OUTPUT) {
            if (param & HDA_AMP_SET_LEFT)  g_alc_out_l[nid] = val;
            if (param & HDA_AMP_SET_RIGHT) g_alc_out_r[nid] = val;
        }
        return 0u;
    }
    switch (verb) {
    case HDA_VERB_PARAMETERS:
        if (nid == HDA_NODE_ROOT) {
            if (param == HDA_PAR_VENDOR_ID)  return 0x10EC0269u;
            if (param == HDA_PAR_NODE_COUNT) return (0x01u << 16) | 1u;
            return 0u;
        }
        if (nid == 0x01u) {
            if (param == HDA_PAR_FUNCTION_TYPE) return HDA_GRP_AUDIO_FUNCTION;
            if (param == HDA_PAR_NODE_COUNT)    return (0x02u << 16) | 0x22u;
            if (param == HDA_PAR_AMP_OUT_CAP)   return (1u << 31) | (1u << 16) | (0x57u << 8) | 0x57u;
            return 0u;
        }
        if (nid == 0x02u || nid == 0x03u) {
            if (param == HDA_PAR_AUDIO_WIDGET_CAP)
                return (HDA_WID_AUD_OUT << HDA_WCAP_TYPE_SHIFT) | HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP | HDA_WCAP_AMP_OVRD | HDA_WCAP_POWER;
            if (param == HDA_PAR_AMP_OUT_CAP) return (1u << 31) | (1u << 16) | (0x57u << 8) | 0x57u;
            return 0u;
        }
        if (nid == 0x08u) {
            if (param == HDA_PAR_AUDIO_WIDGET_CAP)
                return (HDA_WID_AUD_IN << HDA_WCAP_TYPE_SHIFT) | HDA_WCAP_STEREO | HDA_WCAP_CONN_LIST | HDA_WCAP_POWER;
            if (param == HDA_PAR_CONNLIST_LEN) return 1u;
            return 0u;
        }
        if (nid == 0x14u || nid == 0x15u) {
            if (param == HDA_PAR_AUDIO_WIDGET_CAP)
                return (HDA_WID_PIN << HDA_WCAP_TYPE_SHIFT) | HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP | HDA_WCAP_AMP_OVRD | HDA_WCAP_CONN_LIST | HDA_WCAP_POWER;
            if (param == HDA_PAR_AMP_OUT_CAP)  return (1u << 31);
            if (param == HDA_PAR_PIN_CAP)      return HDA_PINCAP_OUT | HDA_PINCAP_EAPD | ((nid == 0x15u) ? (HDA_PINCAP_HP_DRV | HDA_PINCAP_PRES_DETECT) : 0u);
            if (param == HDA_PAR_CONNLIST_LEN) return 1u;
            return 0u;
        }
        if (nid == 0x18u) {
            if (param == HDA_PAR_AUDIO_WIDGET_CAP) return (HDA_WID_PIN << HDA_WCAP_TYPE_SHIFT) | HDA_WCAP_STEREO | HDA_WCAP_POWER;
            if (param == HDA_PAR_PIN_CAP) return HDA_PINCAP_IN;
            return 0u;
        }
        if (nid == 0x23u) {
            if (param == HDA_PAR_AUDIO_WIDGET_CAP) return (HDA_WID_AUD_MIX << HDA_WCAP_TYPE_SHIFT) | HDA_WCAP_STEREO | HDA_WCAP_CONN_LIST;
            if (param == HDA_PAR_CONNLIST_LEN) return 1u;
            return 0u;
        }
        return 0u;
    case HDA_VERB_GET_SUBSYSTEM_ID: return 0x10EC0000u;
    case HDA_VERB_GET_CONFIG_DEFAULT:
        if (nid == 0x14u) return (HDA_PORT_CONN_FIXED << 30) | (HDA_JACK_SPEAKER << 20);
        if (nid == 0x15u) return (HDA_PORT_CONN_JACK << 30)  | (HDA_JACK_HP_OUT << 20);
        if (nid == 0x18u) return (HDA_PORT_CONN_JACK << 30)  | (HDA_JACK_MIC_IN << 20);
        return (HDA_PORT_CONN_NONE << 30);
    case HDA_VERB_GET_CONNECT_LIST:
        if (nid == 0x14u) return 0x03u;
        if (nid == 0x15u) return 0x02u;
        if (nid == 0x08u) return 0x23u;
        if (nid == 0x23u) return 0x18u;
        return 0u;
    default:
        return 0u;
    }
}

static uint32_t glk_hdmi_verb(uint8_t nid, uint16_t verb, uint16_t param) {
    if (nid >= MAX_MOCK_NIDS) return 0u;
    if (verb == HDA_VERB4_SET_STREAM_FORMAT) { g_hdmi_fmt[nid] = param; return 0u; }
    switch (verb) {
    case HDA_VERB_PARAMETERS:
        if (nid == HDA_NODE_ROOT) {
            if (param == HDA_PAR_VENDOR_ID)  return 0x8086280Du; /* Intel Geminilake HDMI */
            if (param == HDA_PAR_NODE_COUNT) return (0x01u << 16) | 1u;
            return 0u;
        }
        if (nid == 0x01u) {
            if (param == HDA_PAR_FUNCTION_TYPE) return HDA_GRP_AUDIO_FUNCTION;
            if (param == HDA_PAR_NODE_COUNT) {
                /* Before vendor NID 0x0B verb 0x781 unlock, only expose up to 0x05 */
                uint8_t cnt = (g_hdmi_vendor_reg & HDA_INTEL_EN_ALL_PIN_CVTS) ? 6u : 4u;
                return (0x02u << 16) | cnt;
            }
            return 0u;
        }
        if (nid == 0x02u || nid == 0x03u || nid == 0x04u) {
            if (param == HDA_PAR_AUDIO_WIDGET_CAP)
                return (HDA_WID_AUD_OUT << HDA_WCAP_TYPE_SHIFT) | HDA_WCAP_DIGITAL | HDA_WCAP_POWER | (1u << 0);
            return 0u;
        }
        if (nid == 0x05u || nid == 0x06u || nid == 0x07u) {
            if (param == HDA_PAR_AUDIO_WIDGET_CAP)
                return (HDA_WID_PIN << HDA_WCAP_TYPE_SHIFT) | HDA_WCAP_STEREO | HDA_WCAP_OUT_AMP |
                       HDA_WCAP_AMP_OVRD | HDA_WCAP_CONN_LIST | HDA_WCAP_DIGITAL | HDA_WCAP_POWER;
            if (param == HDA_PAR_AMP_OUT_CAP)  return (1u << 31);
            if (param == HDA_PAR_PIN_CAP)      return HDA_PINCAP_OUT | HDA_PINCAP_HDMI | HDA_PINCAP_DP | HDA_PINCAP_PRES_DETECT;
            if (param == HDA_PAR_CONNLIST_LEN) return (nid == 0x05u || (g_hdmi_vendor_reg & HDA_INTEL_EN_ALL_PIN_CVTS)) ? 3u : 0u;
            return 0u;
        }
        return 0u;
    case HDA_VERB_INTEL_GET_VENDOR:
        return (nid == 0x0Bu) ? (uint32_t)g_hdmi_vendor_reg : 0u;
    case HDA_VERB_INTEL_SET_VENDOR:
        if (nid == 0x0Bu) g_hdmi_vendor_reg = (uint8_t)param;
        return 0u;
    case HDA_VERB_GET_SUBSYSTEM_ID: return 0x80860101u;
    case HDA_VERB_GET_CONFIG_DEFAULT:
        if (nid == 0x05u || nid == 0x06u || nid == 0x07u)
            return 0x18560010u; /* Exact X2L live Pin Default: [Jack] Digital Out at Int HDMI */
        return (HDA_PORT_CONN_NONE << 30);
    case HDA_VERB_GET_CONNECT_LIST:
        if (nid == 0x05u || nid == 0x06u || nid == 0x07u)
            return (0x04u << 16) | (0x03u << 8) | 0x02u;
        return 0u;
    case HDA_VERB_GET_PIN_SENSE:
        return (nid == 0x05u) ? (HDA_PINSENSE_PRESENCE | HDA_PINSENSE_ELDV) : 0u;
    case HDA_VERB_SET_CHANNEL_STREAMID:   g_hdmi_stream[nid] = (uint8_t)param; return 0u;
    case HDA_VERB_SET_PIN_WIDGET_CONTROL: g_hdmi_pinctl[nid] = (uint8_t)param; return 0u;
    case HDA_VERB_SET_DIGI_CONVERT_1:     g_hdmi_digi1[nid]  = (uint8_t)param; return 0u;
    case HDA_VERB_SET_HDMI_DIP_XMIT:      g_hdmi_dip_xmit[nid] = (uint8_t)param; return 0u;
    default:
        return 0u;
    }
}

static void process_corb_to(uint16_t wp) {
    uint16_t mask = (uint16_t)(g_hda.corb_size - 1u);
    while (g_corb_rp != wp) {
        uint32_t cmd, resp = 0u;
        uint8_t cad, nid, top4;
        uint16_t verb, param;
        g_corb_rp = (uint16_t)((g_corb_rp + 1u) & mask);
        cmd = g_hda.corb[g_corb_rp];
        cad = (uint8_t)((cmd >> 28) & 0x0Fu);
        nid = (uint8_t)((cmd >> 20) & 0x7Fu);
        top4 = (uint8_t)((cmd >> 16) & 0x0Fu);
        if (top4 == HDA_VERB4_SET_STREAM_FORMAT || top4 == HDA_VERB4_SET_AMP_GAIN_MUTE) {
            verb = top4; param = (uint16_t)(cmd & 0xFFFFu);
        } else {
            verb = (uint16_t)((cmd >> 8) & 0xFFFu); param = (uint16_t)(cmd & 0xFFu);
        }
        if (cad == 0u) resp = alc269_verb(nid, verb, param);
        else if (cad == 2u) resp = glk_hdmi_verb(nid, verb, param);
        rirb_push(resp, cad);
    }
}

uint8_t  osal_r8 (volatile void *b, uint32_t o) { (void)b; return (o < MOCK_MMIO_SIZE) ? m_r8(o) : 0xFFu; }
uint16_t osal_r16(volatile void *b, uint32_t o) { (void)b; return (o + 2u <= MOCK_MMIO_SIZE) ? m_r16(o) : 0xFFFFu; }
uint32_t osal_r32(volatile void *b, uint32_t o) { (void)b; return (o + 4u <= MOCK_MMIO_SIZE) ? m_r32(o) : 0xFFFFFFFFu; }
void osal_w8 (volatile void *b, uint32_t o, uint8_t v) {
    (void)b; if (o >= MOCK_MMIO_SIZE) return;
    if (o == HDA_REG_RIRBSTS || o == HDA_REG_CORBSTS) m_w8(o, (uint8_t)(m_r8(o) & ~v));
    else if (o == HDA_REG_CORBSIZE || o == HDA_REG_RIRBSIZE) m_w8(o, (uint8_t)(0x40u | (v & 0x03u)));
    else m_w8(o, v);
}
void osal_w16(volatile void *b, uint32_t o, uint16_t v) {
    (void)b; if (o + 2u > MOCK_MMIO_SIZE) return;
    if (o == HDA_REG_STATESTS) m_w16(o, (uint16_t)(m_r16(o) & ~v));
    else if (o == HDA_REG_CORBRP) m_w16(o, (v & HDA_CORBRP_RST) ? HDA_CORBRP_RST : 0u);
    else if (o == HDA_REG_RIRBWP) { if (v & HDA_RIRBWP_RST) { g_rirb_wp = 0; m_w16(o, 0u); } }
    else if (o == HDA_REG_CORBWP) { m_w16(o, v); if (m_r8(HDA_REG_CORBCTL) & HDA_CORBCTL_RUN) process_corb_to(v); }
    else m_w16(o, v);
}
void osal_w32(volatile void *b, uint32_t o, uint32_t v) {
    (void)b; if (o + 4u > MOCK_MMIO_SIZE) return;
    if (o == HDA_REG_GCTL) {
        uint32_t prev = m_r32(HDA_REG_GCTL);
        m_w32(o, v);
        if (!(prev & HDA_GCTL_RESET) && (v & HDA_GCTL_RESET)) m_w16(HDA_REG_STATESTS, 0x0005u);
    } else m_w32(o, v);
}

void test_main(void) {
    int rc;
    uint8_t *dma_buf;
    uint64_t dma_phys = 0;

    memset(g_mmio_buf, 0, sizeof(g_mmio_buf));
    m_w16(HDA_REG_GCAP, (4u << 12) | (4u << 8) | 0x01u);
    m_w8(HDA_REG_VMAJ, 0x01u);
    m_w8(HDA_REG_CORBSIZE, 0x42u);
    m_w8(HDA_REG_RIRBSIZE, 0x42u);
    g_hdmi_vendor_reg = 0u;

    rc = hda_init(&g_hda, (volatile void *)g_mmio_buf, 1u);
    TEST_ASSERT(rc == 0, "hda_init failed (%d)", rc);
    rc = hda_probe_codecs(&g_hda);
    TEST_ASSERT(rc == 0, "hda_probe_codecs failed (%d)", rc);

    TEST_ASSERT(g_hda.codec_found && g_hda.vendor_id == 0x10EC0269u, "ALC269VC missing");
    TEST_ASSERT(g_hda.hdmi.found && g_hda.hdmi.vendor_id == 0x8086280Du,
                "GLK HDMI 0x8086280D missing");
    TEST_ASSERT((g_hdmi_vendor_reg & HDA_INTEL_EN_ALL_PIN_CVTS) != 0u,
                "GLK vendor NID 0x0B verb 0x781 unlock was not applied");
    TEST_ASSERT(g_hda.hdmi.num_paths >= 2u,
                "Expected >= 2 GLK HDMI paths unlocked, got %u", g_hda.hdmi.num_paths);

    dma_buf = (uint8_t *)osal_dma_alloc(4096u, 128u, &dma_phys);
    TEST_ASSERT(dma_buf != NULL, "dma alloc failed");
    TEST_ASSERT(hda_stream_alloc_bdl(&g_hda.out_stream) == 0, "BDL alloc failed");
    rc = hda_stream_setup(&g_hda, &g_hda.out_stream, dma_phys, 4096u, 4u, hda_encode_format(48000u, 16u, 2u));
    TEST_ASSERT(rc == 0, "hda_stream_setup failed (%d)", rc);
    TEST_ASSERT(g_hdmi_fmt[0x02u] == hda_encode_format(48000u, 16u, 2u),
                "GLK HDMI converter 0x02 format not programmed");
    TEST_ASSERT((g_hdmi_pinctl[0x05u] & HDA_PINCTL_OUT_EN) != 0u,
                "GLK HDMI pin 0x05 OUT_EN not set");
    TEST_ASSERT(g_hdmi_dip_xmit[0x05u] == HDA_DIP_XMIT_BEST,
                "GLK HDMI pin 0x05 InfoFrame DIP not enabled");
    hda_shutdown(&g_hda);

    kprintf("TEST PASS: hda_hdmi_glk\n");
    qemu_exit(0x10);
}
