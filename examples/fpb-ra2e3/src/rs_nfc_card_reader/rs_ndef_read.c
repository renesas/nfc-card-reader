/***********************************************************************************************************************
 * Copyright (c) 2026 Renesas Electronics Corporation and/or its affiliates
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * rs_ndef_read.c
 *
 * NDEF message reading for NFC Forum Type 2, 4 and 5 Tags and MIFARE
 * Classic (small-footprint readers over rs_nfc_ptx_data_exchange()) and
 * Type 3 Tags (ptxNDEF_T3TOP component).
 *
 * Also contains the module-internal NDEF message record parser
 * (rs_ndef_decode_message) which fills rs_nfc_card_result_t.decoded.
 *
 * NO printing — all results go into the caller's rs_nfc_card_result_t.
 **********************************************************************************************************************/

#include "rs_nfc_reader.h"
#include "rs_nfc_ptx105r.h"
#include "ptx_IOT_READER.h"
#include "ptxNDEF_T3TOP.h"
#include <string.h>

/***********************************************************************************************************************
 * Constants
 **********************************************************************************************************************/
#define RX_BUF_SIZE   RS_NFC_PTX_RX_BUF_SIZE
#define TX_BUF_SIZE   RS_NFC_PTX_TX_BUF_SIZE

/* NDEF message decoder — module-internal; the parsed records are exposed to
 * the application via rs_nfc_card_result_t.decoded. */
static rs_status_t rs_ndef_decode_message(const uint8_t     * msg,
                                          uint32_t            len,
                                          rs_ndef_decoded_t * out);

/***********************************************************************************************************************
 * Helpers for TLV-area tags (Type 2, Type 5): incremental read + verdict
 **********************************************************************************************************************/

/* True when no more data is needed: the NDEF TLV is complete, a Terminator /
 * non-TLV byte was found, or 16+ bytes were read that are all NULL TLVs
 * (empty, formatted tag - do not scan the whole data area). */
static bool tlv_area_done (const uint8_t * a, uint32_t got)
{
    uint32_t off;
    uint32_t len;
    uint8_t  r = rs_ndef_tlv_find(a, got, &off, &len);

    if ((RS_NDEF_TLV_COMPLETE == r) || (RS_NDEF_TLV_NONE == r))
    {
        return true;
    }

    if ((RS_NDEF_TLV_MORE == r) && (got >= 16u))
    {
        uint32_t z = 0u;

        while ((z < got) && (0u == a[z]))
        {
            z++;
        }

        return (z == got);
    }

    return false;
}

/* Final verdict on the TLV area collected in res->ndef_data[0..got):
 * a declared message length above the cap is "too large" (never silently
 * truncated), an NDEF TLV that is not complete is a read failure. */
static rs_status_t tlv_area_result (rs_nfc_card_result_t * res, uint32_t got, uint32_t cap)
{
    uint32_t off = 0u;
    uint32_t len = 0u;
    uint8_t  r   = rs_ndef_tlv_find(res->ndef_data, got, &off, &len);

    if ((RS_NDEF_TLV_COMPLETE == r) || (RS_NDEF_TLV_PARTIAL == r))
    {
        if (len > cap)
        {
            return RS_ERR_NDEF_TOO_LARGE;
        }

        if (RS_NDEF_TLV_PARTIAL == r)
        {
            return RS_ERR_READ_FAIL;     /* message runs past what could be read */
        }
    }

    return rs_ndef_parse_tlv_area(res->ndef_data, got, res, cap);
}

/***********************************************************************************************************************
 * Type 4 Tag NDEF Read (NFC Forum T4T 2.0 / 3.0, ISO-DEP A and B)
 *
 * APDUs go through rs_nfc_ptx_data_exchange(); the PTX105R handles the
 * ISO-DEP block framing, the response ends with SW1 SW2.
 **********************************************************************************************************************/
#define T4T_CHUNK_MAX   128u            /* bytes per READ BINARY (also capped by MLe) */

/* Send an APDU; RS_OK only for SW 90 00. *rx_len in: capacity, out: data length. */
static rs_status_t t4t_apdu (const uint8_t * apdu, uint32_t len, uint8_t * rx, uint32_t * rx_len)
{
    if ((RS_OK != rs_nfc_ptx_data_exchange(apdu, len, rx, rx_len)) || (*rx_len < 2u) ||
        (0x90u != rx[*rx_len - 2u]) || (0x00u != rx[*rx_len - 1u]))
    {
        return RS_ERR_READ_FAIL;
    }

    *rx_len -= 2u;

    return RS_OK;
}

static rs_status_t t4t_select_file (uint16_t fid, uint8_t * rx)
{
    uint8_t  apdu[7] = { 0x00u, 0xA4u, 0x00u, 0x0Cu, 0x02u, (uint8_t) (fid >> 8), (uint8_t) fid };
    uint32_t n       = T4T_CHUNK_MAX + 2u;

    return t4t_apdu(apdu, sizeof(apdu), rx, &n);
}

/* READ BINARY exactly `len` bytes at offset `off` into `out`. */
static rs_status_t t4t_read_binary (uint16_t off, uint8_t len, uint8_t * out, uint8_t * rx)
{
    uint8_t  apdu[5] = { 0x00u, 0xB0u, (uint8_t) (off >> 8), (uint8_t) off, len };
    uint32_t n       = T4T_CHUNK_MAX + 2u;

    if ((RS_OK != t4t_apdu(apdu, sizeof(apdu), rx, &n)) || (n != len))
    {
        return RS_ERR_READ_FAIL;
    }

    (void)memcpy(out, rx, len);

    return RS_OK;
}

static rs_status_t read_t4t_ndef (rs_nfc_card_result_t * res, uint32_t cap)
{
    /* NDEF Tag Application (D2760000850101), Select by name, Le = 00 */
    static const uint8_t sel_app[13] = { 0x00u, 0xA4u, 0x04u, 0x00u, 0x07u,
                                         0xD2u, 0x76u, 0x00u, 0x00u, 0x85u, 0x01u, 0x01u, 0x00u };
    uint8_t  rx[T4T_CHUNK_MAX + 2u];
    uint8_t  cc[15];
    uint32_t n = sizeof(rx);

    res->tag_type_name = "ISO-DEP (Type 4 Tag / ISO 14443-4)";

    /* CC file E103: CCLEN(2) ver(1) MLe(2) MLc(2) NDEF-File-Control TLV 04 06:
     * FID(2) max size(2) read access(1) write access(1) */
    if ((RS_OK != t4t_apdu(sel_app, sizeof(sel_app), rx, &n)) ||
        (RS_OK != t4t_select_file(0xE103u, rx)) ||
        (RS_OK != t4t_read_binary(0u, sizeof(cc), cc, rx)) ||
        (0x04u != cc[7]) || (0x00u != cc[13]))
    {
        return RS_ERR_NDEF_UNSUPPORTED;     /* no NDEF application / CC, or not readable */
    }

    uint16_t mle   = (uint16_t) (((uint16_t) cc[3] << 8) | cc[4]);
    uint16_t fsize = (uint16_t) (((uint16_t) cc[11] << 8) | cc[12]);
    uint8_t  chunk = (mle < T4T_CHUNK_MAX) ? (uint8_t) mle : (uint8_t) T4T_CHUNK_MAX;

    res->data_area_size = fsize;
    res->writeable      = (0x00u == cc[14]);

    uint8_t nlen_b[2];

    if ((0u == chunk) ||
        (RS_OK != t4t_select_file((uint16_t) (((uint16_t) cc[9] << 8) | cc[10]), rx)) ||
        (RS_OK != t4t_read_binary(0u, 2u, nlen_b, rx)))
    {
        return RS_ERR_READ_FAIL;
    }

    uint32_t nlen = ((uint32_t) nlen_b[0] << 8) | nlen_b[1];

    if (nlen > cap)
    {
        return RS_ERR_NDEF_TOO_LARGE;
    }

    if ((nlen + 2u) > fsize)
    {
        return RS_ERR_READ_FAIL;            /* NLEN inconsistent with the file size */
    }

    uint32_t got = 0u;

    while (got < nlen)
    {
        uint32_t left = nlen - got;
        uint8_t  take = (left < chunk) ? (uint8_t) left : chunk;

        if (RS_OK != t4t_read_binary((uint16_t) (2u + got), take, &res->ndef_data[got], rx))
        {
            return RS_ERR_READ_FAIL;        /* propagate (spec 3.4.2 F-15) */
        }

        got += take;
    }

    res->ndef_len     = (uint16_t) nlen;
    res->ndef_present = (nlen > 0u);

    return RS_OK;
}

/***********************************************************************************************************************
 * Type 5 Tag NDEF Read (NFC Forum T5T 1.0 / ISO 15693)
 *
 * Non-addressed READ SINGLE BLOCK (high data rate), single tag in the field.
 * The PTX105R appends one RF status byte (0 = OK).
 **********************************************************************************************************************/
#define T5T_BLOCK_MAX   32u             /* largest block size handled       */
#define T5T_RETRIES     3u              /* retries on an RF error per block */

/* Read block `blk` into out; returns the block size, 0 on error. */
static uint8_t t5t_read_block (uint8_t blk, uint8_t * out)
{
    uint8_t cmd[3] = { 0x02u, 0x20u, blk };   /* flags: high data rate; READ SINGLE BLOCK */
    uint8_t rx[T5T_BLOCK_MAX + 3u];

    for (uint8_t t = 0u; t < T5T_RETRIES; t++)
    {
        uint32_t n = sizeof(rx);

        /* response: flags(1) data(bs) RF status(1); flags bit0 = error */
        if ((RS_OK == rs_nfc_ptx_data_exchange(cmd, sizeof(cmd), rx, &n)) &&
            (n >= 3u) && (0u == rx[n - 1u]) && (0u == (rx[0] & 0x01u)))
        {
            (void)memcpy(out, &rx[1], n - 2u);

            return (uint8_t) (n - 2u);
        }
    }

    return 0u;
}

static rs_status_t read_t5t_ndef (rs_nfc_card_result_t * res, uint32_t cap)
{
    uint8_t blk[T5T_BLOCK_MAX];
    uint8_t cc[8];

    res->tag_type_name = "NFC Forum Type 5 Tag (T5T/ISO 15693)";

    uint8_t bs = t5t_read_block(0u, blk);

    if (bs < 4u)
    {
        return RS_ERR_NDEF_UNSUPPORTED;
    }

    (void)memcpy(cc, blk, 4u);

    /* CC: magic E1/E2, version 1.x (bits 7-6), read access granted (bits 3-2) */
    if (((0xE1u != cc[0]) && (0xE2u != cc[0])) || (0x40u != (cc[1] & 0xC0u)) || (0u != (cc[1] & 0x0Cu)))
    {
        return RS_ERR_NDEF_UNSUPPORTED;     /* blank / not NDEF formatted / no read access */
    }

    /* MLEN/8 in byte 2; 0 -> 8-byte CC with MLEN/8 in bytes 6-7 */
    uint8_t ccsize = (0u != cc[2]) ? 4u : 8u;

    if (8u == ccsize)
    {
        if (bs >= 8u)
        {
            (void)memcpy(&cc[4], &blk[4], 4u);
        }
        else if (t5t_read_block(1u, &cc[4]) < 4u)
        {
            return RS_ERR_READ_FAIL;
        }
        else
        {
            /* second CC block read */
        }
    }

    uint32_t mlen = (4u == ccsize) ? ((uint32_t) cc[2] * 8u)
                                   : ((((uint32_t) cc[6] << 8) | cc[7]) * 8u);

    res->data_area_size = mlen;
    res->writeable      = (0u == (cc[1] & 0x03u));

    /* Collect the TLV area (after the CC) into res->ndef_data, block by block,
     * until the NDEF TLV is complete, a Terminator / non-TLV byte is found, or
     * the data area / buffer ends. */
    uint32_t got  = 0u;
    uint32_t pos  = ccsize;                 /* byte address of the next TLV byte */
    uint32_t end  = ccsize + mlen;

    while ((pos < end) && (got < RS_NFC_NDEF_MAX_BYTES) && !tlv_area_done(res->ndef_data, got))
    {
        uint32_t b = pos / bs;

        if ((b > 0xFFu) || (t5t_read_block((uint8_t) b, blk) != bs))
        {
            return RS_ERR_READ_FAIL;
        }

        uint32_t from = pos - (b * bs);
        uint32_t take = bs - from;

        if (take > (RS_NFC_NDEF_MAX_BYTES - got))
        {
            take = RS_NFC_NDEF_MAX_BYTES - got;
        }

        (void)memcpy(&res->ndef_data[got], &blk[from], take);
        got += take;
        pos += take;
    }

    return tlv_area_result(res, got, cap);
}

/***********************************************************************************************************************
 * Type 3 Tag NDEF Read — via PTX SDK ptxNDEF_T3TOP component
 **********************************************************************************************************************/

static rs_status_t read_t3t_ndef (rs_nfc_card_result_t * res, uint32_t cap)
{
    res->tag_type_name = "NFC Forum Type 3 Tag (T3T/FeliCa)";

    rs_status_t st = rs_nfc_ptx_ndef_t3t_open();

    if (RS_OK != st)
    {
        return st;
    }

    struct ptxNDEF_T3TOP * t3t = rs_nfc_ptx_get_ndef_t3t_comp();

    ptxStatus_t ptx_st = ptxNDEF_T3TOpCheckMessage(t3t);

    if (ptxStatus_Success != ptx_st)
    {
        rs_nfc_ptx_ndef_t3t_close();
        res->ndef_present   = false;
        res->ndef_len       = 0;

        return RS_ERR_NDEF_UNSUPPORTED;
    }

    /* Ask the SDK for one byte more than the caller's cap so an oversized
     * message is detectable instead of being silently clamped to the cap
     * (spec 3.4.2 F-03 / 3.2.2 T-19). res->ndef_data is always
     * RS_NFC_NDEF_MAX_BYTES, so the probe byte is in bounds whenever
     * cap < RS_NFC_NDEF_MAX_BYTES. */
    uint32_t msg_len = (cap < (uint32_t) RS_NFC_NDEF_MAX_BYTES) ? (cap + 1u) : cap;
    ptx_st = ptxNDEF_T3TOpReadMessage(t3t, res->ndef_data, &msg_len);

    if (ptxStatus_Success == ptx_st)
    {
        if (msg_len > cap)
        {
            res->ndef_present = false;
            res->ndef_len     = 0;
            st                = RS_ERR_NDEF_TOO_LARGE;
        }
        else
        {
            res->ndef_len     = (uint16_t) msg_len;
            res->ndef_present = (msg_len > 0u);
        }
    }
    else
    {
        /* The SDK could not read the message off an NDEF-formatted card.
         * Propagate it (spec 3.4.2 F-15) instead of reporting success with
         * an empty result, which hid read failures from the application. */
        res->ndef_present = false;
        res->ndef_len     = 0;
        st                = RS_ERR_READ_FAIL;
    }

    /* Extract CC metadata from the SDK T3TOP component.
     * NmaxB is the maximum number of 16-byte blocks available for NDEF data.
     * RWFlag: 0x00 = read-only, non-zero = read/write. */
    res->data_area_size = (uint32_t) t3t->CCParams.NmaxB * PTX_T3T_BLOCK_SIZE;
    res->writeable      = (0x00u != t3t->CCParams.RWFlag);

    rs_nfc_ptx_ndef_t3t_close();

    return st;  /* RS_ERR_READ_FAIL if the SDK read failed */
}

/***********************************************************************************************************************
 * Type 2 Tag NDEF Read — hand-rolled (small footprint, proven)
 **********************************************************************************************************************/
static rs_status_t read_t2t_ndef (rs_nfc_card_result_t * res, uint32_t ndef_cap)
{
    uint8_t  rx[24];                  /* READ answer: 16 data bytes + RF status byte */
    uint8_t  cmd[2];
    uint32_t rx_len;

    /* READ block 3 -> CC (response = blocks 3..6, 16 bytes) */
    cmd[0] = 0x30; cmd[1] = 0x03;
    rx_len = sizeof(rx);
    rs_status_t st = rs_nfc_ptx_data_exchange(cmd, 2u, rx, &rx_len);

    if ((RS_OK != st) || (rx_len < 4u))
    {
        return RS_ERR_NDEF_UNSUPPORTED;
    }

    /* CC: [0]=magic(0xE1) [1]=version [2]=size(x8) [3]=access */
    if (0xE1u != rx[0])
    {
        return RS_ERR_NDEF_UNSUPPORTED;  /* not NDEF formatted */
    }

    uint32_t data_area  = (uint32_t) rx[2] * 8u;
    uint8_t  wa_nibble  = (uint8_t) (rx[3] & 0x0Fu);

    res->data_area_size = data_area;
    res->writeable      = (0x00u == wa_nibble);
    res->tag_type_name  = "NFC Forum Type 2 Tag (T2T)";

    /* Read the data area (from block 4) straight into res->ndef_data, 16
     * bytes per READ, only until the NDEF TLV is complete (or a Terminator /
     * non-TLV byte / an empty area is found), the data area ends, or the
     * RS_NFC_NDEF_MAX_BYTES buffer is full. */
    uint32_t limit = ((0u != data_area) && (data_area < RS_NFC_NDEF_MAX_BYTES))
                     ? data_area : (uint32_t) RS_NFC_NDEF_MAX_BYTES;
    uint32_t got   = 0u;
    uint8_t  block = 4u;

    while ((got < limit) && !tlv_area_done(res->ndef_data, got))
    {
        cmd[0] = 0x30; cmd[1] = block;
        rx_len = sizeof(rx);
        st = rs_nfc_ptx_data_exchange(cmd, 2u, rx, &rx_len);

        if ((RS_OK != st) || (rx_len < 16u))
        {
            break;                        /* judged below: incomplete -> read fail */
        }

        uint32_t take = ((got + 16u) > limit) ? (limit - got) : 16u;

        (void)memcpy(&res->ndef_data[got], rx, take);
        got += take;

        if ((uint32_t) block + 4u > 0xFFu)
        {
            break;
        }

        block = (uint8_t) (block + 4u);
    }

    return tlv_area_result(res, got, ndef_cap);
}

/***********************************************************************************************************************
 * TLV area walker (shared by T2T and MIFARE Classic)
 **********************************************************************************************************************/
uint8_t rs_ndef_tlv_find (const uint8_t * a, uint32_t got, uint32_t * off, uint32_t * len)
{
    uint32_t p = 0u;

    while (p < got)
    {
        uint8_t t = a[p++];

        if (0x00u == t)
        {
            continue;                       /* NULL TLV */
        }

        if ((0xFEu == t) || ((t > 0x03u) && (0xFDu != t)))
        {
            return RS_NDEF_TLV_NONE;        /* Terminator, or not a TLV area */
        }

        if (p >= got)
        {
            break;
        }

        uint32_t l = a[p++];

        if (0xFFu == l)                     /* 3-byte length form */
        {
            if ((p + 2u) > got)
            {
                break;
            }

            l = ((uint32_t) a[p] << 8) | a[p + 1u];
            p += 2u;
        }

        if (0x03u == t)                     /* NDEF Message TLV */
        {
            *off = p;
            *len = l;

            return ((p + l) <= got) ? RS_NDEF_TLV_COMPLETE : RS_NDEF_TLV_PARTIAL;
        }

        p += l;                             /* skip Lock / Memory / Proprietary TLVs */
    }

    return RS_NDEF_TLV_MORE;
}

rs_status_t rs_ndef_parse_tlv_area (const uint8_t        * data_buf,
                                    uint32_t               got,
                                    rs_nfc_card_result_t * res,
                                    uint32_t               ndef_cap)
{
    uint32_t p = 0u;
    uint32_t l = 0u;
    uint8_t  r = rs_ndef_tlv_find(data_buf, got, &p, &l);

    res->ndef_present = false;
    res->ndef_len     = 0;

    if ((RS_NDEF_TLV_COMPLETE != r) && (RS_NDEF_TLV_PARTIAL != r))
    {
        return RS_ERR_NDEF_UNSUPPORTED;     /* no NDEF TLV: not NDEF-bearing (T-18) */
    }

    if (RS_NDEF_TLV_PARTIAL == r)
    {
        l = got - p;                        /* message runs past the area read */
    }

    /* An NDEF message larger than the caller's cap is an error, not a silent
     * truncation: the application would otherwise parse a half message and
     * never know (spec 3.4.2 F-03 / 3.2.2 T-19). */
    if (l > ndef_cap)
    {
        return RS_ERR_NDEF_TOO_LARGE;
    }

    (void)memmove(res->ndef_data, &data_buf[p], l);   /* may alias */
    res->ndef_len     = (uint16_t) l;
    res->ndef_present = (l > 0u);

    return RS_OK;
}

/***********************************************************************************************************************
 * Public API
 **********************************************************************************************************************/

rs_status_t rs_ndef_read_card_info (ptxIoTRd_CardProtocol_t protocol,
                                    rs_nfc_card_result_t * result,
                                    uint32_t               max_ndef_bytes)
{
    if (NULL == result)
    {
        return RS_ERR_INVALID_CFG;
    }

    /* Clear the extended fields */
    result->ndef_present   = false;
    result->ndef_len       = 0;
    result->data_area_size = 0;
    result->writeable      = false;
    result->tag_type_name  = NULL;
    (void)memset(&result->decoded, 0, sizeof(result->decoded));

    /* Clamp the caller-supplied cap to the on-stack / result buffer size.
     * 0 (unspecified) falls back to the max. */
    uint32_t cap = ((0u == max_ndef_bytes) || (max_ndef_bytes > RS_NFC_NDEF_MAX_BYTES))
                   ? (uint32_t) RS_NFC_NDEF_MAX_BYTES
                   : max_ndef_bytes;

    rs_status_t st;

    switch (protocol)
    {
        case Prot_ISODEP: st = read_t4t_ndef(result, cap); break;
        case Prot_T2T:
#if RS_NFC_MFC_ENABLE
            st = rs_nfc_ptx_is_mfc() ? rs_mfc_read_ndef(result, cap)
                                     : read_t2t_ndef(result, cap);
#else
            st = read_t2t_ndef(result, cap);
#endif
            break;
        case Prot_T5T:    st = read_t5t_ndef(result, cap); break;
        case Prot_T3T:    st = read_t3t_ndef(result, cap); break;

        case Prot_NFCDEP:
            result->tag_type_name = "NFC-DEP (Peer-to-Peer)";
            return RS_OK;

        default:
            result->tag_type_name = "Unknown";
            return RS_OK;
    }

    /* Parse the raw NDEF message into records for the application. */
    if (result->ndef_present && (result->ndef_len > 0u))
    {
        (void)rs_ndef_decode_message(result->ndef_data,
                                     (uint32_t) result->ndef_len,
                                     &result->decoded);
    }

    return st;
}

/***********************************************************************************************************************
 * NDEF message decoder
 **********************************************************************************************************************/

static rs_status_t rs_ndef_decode_message (const uint8_t     * msg,
                                           uint32_t            len,
                                           rs_ndef_decoded_t * out)
{
    uint32_t pos = 0;
    uint8_t hdr;
    bool mb;
    bool me;
    bool sr;
    bool il;
    uint8_t type_len;
    uint32_t payload_len;
    uint8_t copy_type;
    uint8_t id_len;

    if (NULL == out)
    {
        return RS_ERR_INVALID_CFG;
    }

    (void)memset(out, 0, sizeof(*out));

    if ((NULL == msg) || (0u == len))
    {
        return RS_ERR_NOT_FOUND;
    }

    while (pos < len)
    {
        if (out->record_count >= RS_NDEF_MAX_RECORDS)
        {
            out->truncated = true;
            break;
        }

        rs_ndef_record_t * rec = &out->records[out->record_count];
        hdr = msg[pos++];
        rec->flags = hdr;
        rec->tnf   = (uint8_t) (hdr & 0x07u);

        mb = (0u != (hdr & 0x80u));
        me = (0u != (hdr & 0x40u));
        sr = (0u != (hdr & 0x10u));
        il = (0u != (hdr & 0x08u));
        (void)mb;

        if (pos >= len)
        {
            break;
        }

        type_len = msg[pos++];

        if (sr)
        {
            if (pos >= len)
            {
                break;
            }

            payload_len = (uint32_t) msg[pos++];
        }
        else
        {
            if ((pos + 4u) > len)
            {
                break;
            }

            payload_len = ((uint32_t) msg[pos] << 24) |
                          ((uint32_t) msg[pos + 1u] << 16) |
                          ((uint32_t) msg[pos + 2u] << 8) |
                          ((uint32_t) msg[pos + 3u]);
            pos += 4u;
        }

        id_len = 0;

        if (il)
        {
            if (pos >= len)
            {
                break;
            }

            id_len = msg[pos++];
        }

        if ((pos + type_len) > len)
        {
            break;
        }

        copy_type = (type_len <= RS_NDEF_MAX_TYPE_LEN)
                            ? type_len : RS_NDEF_MAX_TYPE_LEN;
        (void)memcpy(rec->type, &msg[pos], copy_type);
        rec->type_len = type_len;
        pos += type_len;

        if ((pos + id_len) > len)
        {
            break;
        }

        pos += id_len;

        if ((pos + payload_len) > len)
        {
            break;
        }

        rec->payload     = &msg[pos];
        rec->payload_len = payload_len;
        pos += payload_len;

        out->record_count++;

        if (me)
        {
            break;
        }
    }

    return RS_OK;
}
