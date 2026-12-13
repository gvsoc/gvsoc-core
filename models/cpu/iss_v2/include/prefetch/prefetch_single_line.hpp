/*
 * Copyright (C) 2020 GreenWaves Technologies, SAS, ETH Zurich and
 *                    University of Bologna
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Authors: Germain Haugou, GreenWaves Technologies (germain.haugou@greenwaves-technologies.com)
 */

#pragma once

#include <vp/vp.hpp>
#include <cpu/iss_v2/include/types.hpp>

class PrefetchSingleLine
{
public:
    PrefetchSingleLine(Iss &iss);

    void start() {}
    void stop() {}

    // Reset the prefetcher, which will flush it to make it empty
    void reset(bool active);

    // Flush the prefetch buffer
    void flush();

    // Response callback for the refill
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    static vp::IoRespAck fetch_response(vp::Block *__this, vp::IoReq *req);
#else
    static void fetch_response(vp::Block *__this, vp::IoReq *req);
#endif

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    // io_v2 retry callback. A fetch CAN be denied: several cores share one
    // outstanding-limited path whenever their instruction caches are bypassed
    // (the cluster hierarchical icache boots that way), and the loser of the
    // arbitration gets IO_REQ_DENIED. The request object is held and re-sent
    // from here, as the io_v2 deny/retry handshake requires.
    static void fetch_retry(vp::Block *__this, vp::IoRetryChannel);

    // Refill interface (io_v2 form: retry + resp set at construction).
    vp::IoMaster fetch_itf{&PrefetchSingleLine::fetch_retry, &PrefetchSingleLine::fetch_response};
#else
    // Refill interface (io v1 form: methods set in constructor body).
    vp::IoMaster fetch_itf;
#endif

    // Fetch the given instruction from prefetch buffer
    bool fetch(iss_reg_t pc);

private:
    // Refill of the prefetch buffer
    bool fetch_refill(iss_insn_t *insn, iss_addr_t addr, iss_addr_t index);

    // Callback called when the fetch of the low part is received asynchronously.
    static void fetch_resume_after_low_refill(PrefetchSingleLine *_this);

    // Check if the current instruction fits entirely in the buffer and if not trigger another fetch
    bool fetch_check_overflow(iss_insn_t *insn, int index);

    // Callback called when the high part of the instruction is received asynchronously
    static void fetch_resume_after_high_refill(PrefetchSingleLine *_this);

    // Send a fetch request to refill the buffer
    int fill(iss_addr_t addr);

    // Send the fetch request. `ahead` is the number of cycles the line is asked
    // ahead of its use (0 for a line needed now).
    int send_fetch_req(uint64_t addr, uint8_t *data, uint64_t size, bool is_write, int ahead=0);

    // Stall the core for the latency annotated on a fetch answered inline
    void stall_latency(vp::IoReq *req, int ahead);

protected:
    // A compressed instruction in the last two bytes of the line is complete: the line after
    // it is not fetched for it (a core whose fetch looks at the words it gets, set by it)
    bool tail_compressed_complete = false;
    // True if a fetch latency does not stall the core but is left to a frontend model
    // keeping its own fetch timeline: refill_ready is then the cycle the line refilled last
    // is there
    bool latency_in_timeline = false;
    int64_t refill_ready = -1;
#ifdef CONFIG_GVSOC_ISS_MMU_TLB_ENTRIES
    // With latency_in_timeline, cycles of the page-table walk of the fetch, for the fetch
    // timeline to take: the refill of its line starts after it
    int64_t walk_pending = 0;
    // Takes into the fetch timing the page-table walks of the MMU
    void walk_account();
#endif

private:

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    // Fetch the line at `addr` ahead of its use, while the instruction at
    // `insn_addr` executes
    void fetch_ahead(iss_addr_t insn_addr, iss_opcode_t opcode, iss_addr_t addr);
#endif

    // Can be called to stall the core after a pending refill.
    // The core will be unstalled automatically once the refill is done
    void handle_stall(void (*callback)(PrefetchSingleLine *), iss_insn_t *current_insn);

    // Top component used to access other blocks
    Iss &iss;

    // Prefetch buffer
    uint8_t data[CONFIG_GVSOC_ISS_PREFETCH_SIZE];

    // Start address of the prefetch buffer. Can be -1 to indicate it is empty
    iss_addr_t buffer_start_addr;

    // Request used for sending fetch request to the fetch interface
    vp::IoReq fetch_req;

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    // True while fetch_req has been denied and is waiting for a retry() to be
    // re-sent. No response is coming for it; only the retry can unblock it.
    bool fetch_denied;

    // Config field ``fetch_lookahead``: the line which follows the one being
    // executed is fetched while its last instruction executes, instead of
    // when its first instruction is needed.
    bool lookahead = false;
    // A line fetched ahead is still on its way
    bool lookahead_pending = false;
    // The core is held until it is there
    bool lookahead_waiting = false;
    // Instruction which was executing when the next line was fetched ahead,
    // and its opcode: the buffer holds the next line from then on
    iss_addr_t ahead_insn_addr = -1;
    iss_opcode_t ahead_insn_opcode = 0;
#endif

    // Config field ``fetch_line_buffer``
    bool line_buffer = false;
    // The previous instruction is a compressed one, right before this one
    bool fetch_after_compressed = false;
    // The line fetched ahead is asked for with the last instruction of the line
    bool ahead_late = false;

    // Config field ``fetch_split_jump_stall``: an instruction split over two
    // lines pays one more cycle when it is reached by a jump (the core empties
    // its fetch buffer and asks for both lines again), or when its first line
    // was fetched for it
    bool split_jump_stall = false;
    // Config field ``fetch_width``: bytes the core gets per fetch, if narrower
    // than the line (0 otherwise). A 32-bit instruction split over two of them
    // also pays the extra cycle after a jump.
    int fetch_width = 0;
    // Hold for one cycle the instruction reached by a jump which is split over
    // two fetch words of its line. Returns true if it is held.
    bool word_split_stall(iss_addr_t addr, iss_opcode_t opcode);
#ifdef CONFIG_GVSOC_ISS_LSU_V2
    // Config field ``fetch_ahead_bytes``: the fetch runs this many bytes ahead
    // of the fetch word of the instruction being fetched (0: not modeled)
    int ahead_bytes = 0;
    // Line which was being executed when the next one was asked for ahead: the
    // rest of its instructions are served from here
    uint8_t prev_data[CONFIG_GVSOC_ISS_PREFETCH_SIZE];
    iss_addr_t prev_start_addr;
    // Fetch front: the line in the buffer came in at front_cycle, from its
    // word front_word on, and the core fetches one word per cycle from then
    int64_t front_cycle = 0;
    iss_addr_t front_word = 0;
    // Word a pending fill was sent for
    iss_addr_t fill_word = 0;
    // A line asked for ahead and answered at once is there from this cycle
    int64_t ahead_ready_cycle = 0;
    // First cycle the fetch FIFO had room for the next line, -1 if not yet
    int64_t room_cycle = -1;
    // Fetch with fetch_ahead_bytes. Returns false if the core is held.
    bool fetch_fifo(iss_insn_t *insn, iss_addr_t phys_addr);
    // Ask for the line which follows the buffer, the buffer going to prev_data
    void fetch_ahead_fifo();
    // Hold the core until the line asked for ahead is there
    void wait_lookahead();
#endif
    // Instruction being fetched, and whether the core jumped to it (it does not
    // follow the previous one)
    iss_insn_t *cur_fetch_insn = NULL;
    bool fetch_jumped = false;
    // With fetch_width, the instruction being fetched is the start of a
    // hardware loop reached by its jump back: it was prefetched, and does not
    // pay the extra cycle of an instruction split over two words or lines
    bool hwloop_jumped = false;
    // The first line of the instruction being fetched was fetched for it
    bool low_line_fetched = false;
    // Split instruction waiting one cycle for its second line, and its opcode
    iss_addr_t split_insn_addr = -1;
    iss_opcode_t split_insn_opcode = 0;

    // Callback called when a pending fetch response is received
    void (*fetch_stall_callback)(PrefetchSingleLine *_this);

    // Instruction being fetched, used by callbacks
    iss_insn_t *prefetch_insn;

    // Pending opcode, used by callback when the instruction is split on 2 lines
    iss_opcode_t fetch_stall_opcode;

    // Prefetcher trace
    vp::Trace trace;

    iss_reg_t current_pc;

#ifdef CONFIG_PREFETCHER_FI
    bool registered_with_fic=false;
#endif
};
