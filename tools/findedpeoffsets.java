// Finds and verifies Elite Dangerous RVAs, register ABIs, .pdata UNWIND_INFO
// chained spans, and struct field/witness offsets used by EDPE:
//   - src/cobra_camera_inject.h (Cobra view-constant refresh hook)
//   - src/station_opt_hooks.h   (Optimized Stations engine hooks)
//
// Usage (Headless):
//   analyzeHeadless <proj_dir> <proj_name> -process EliteDangerous64.exe \
//       -noanalysis -postScript FindEdpeOffsets.java edpe_offsets.json
//
// Usage (GUI):
//   Place in Ghidra scripts directory and run from Script Manager.
//   Writes edpe_offsets.json in the current working directory.
//
//@category EDPE
//@author EDPE contributors

import java.io.File;
import java.io.FileWriter;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.FunctionIterator;
import ghidra.program.model.listing.FunctionManager;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.listing.InstructionIterator;
import ghidra.program.model.listing.Listing;
import ghidra.program.model.mem.Memory;
import ghidra.program.model.pcode.FunctionPrototype;
import ghidra.program.model.pcode.HighFunction;
import ghidra.program.model.pcode.HighSymbol;

public class FindEdpeOffsets extends GhidraScript {

    private static final long[] KNOWN_CAMERA_REFRESH_RVAS = {
        0x0594B10L, // Elite Dangerous 4.5.0.0 (build 337337)
        0x05921F0L  // Legacy <= 4.4
    };

    private static final long[] KNOWN_STORE_RVAS = { 0x439F860L };
    private static final long[] KNOWN_RIG_VETO_RVAS = { 0x43A8840L };
    private static final long[] KNOWN_PRODUCER_B_RVAS = { 0x43A0620L, 0x370D280L };
    private static final long[] KNOWN_PAD_READER_RVAS = {
        0x12F0520L, 0x12F79F0L, 0x12F7850L, 0x12F7D90L
    };

    private static final int[] PAD_PROLOGUE_PIN = {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x20
    };
    private static final int STORE_PROLOGUE_LEN = 16;

    private static final long CAMERA_FLAGS_OFFSET = 0x250L;
    private static final Set<Long> CAMERA_BOUND_OFFSETS = new HashSet<>(
        Arrays.asList(0x228L, 0x22CL, 0x260L, 0x264L, 0x28CL, 0x290L)
    );
    private static final Set<Long> STORE_REQUIRED_OFFSETS = new HashSet<>(
        Arrays.asList(0x18L, 0x208L, 0x230L, 0x234L)
    );
    private static final Set<Long> RIG_VETO_REQUIRED_OFFSETS = new HashSet<>(
        Arrays.asList(0x370L, 0x3A8L, 0x629L)
    );

    private static final Pattern HEX_DISP_RE = Pattern.compile("[+\\-]\\s*0x([0-9a-fA-F]+)");

    private static final class DispHit {
        final long relOffset;
        final String insn;

        DispHit(long relOffset, String insn) {
            this.relOffset = relOffset;
            this.insn = insn;
        }
    }

    @Override
    protected void run() throws Exception {
        String[] args = getScriptArgs();
        String outPath = (args != null && args.length > 0 && !args[0].isEmpty())
            ? args[0]
            : new File(System.getProperty("user.dir"), "edpe_offsets.json").getAbsolutePath();

        Address imageBase = currentProgram.getImageBase();
        Memory mem = currentProgram.getMemory();
        Listing listing = currentProgram.getListing();
        FunctionManager fm = currentProgram.getFunctionManager();

        DecompInterface decomp = new DecompInterface();
        decomp.openProgram(currentProgram);

        Map<String, Object> report = new LinkedHashMap<>();
        try {
            report.put("program_name", currentProgram.getName());
            report.put("image_base", hex(imageBase.getOffset()));

            List<Map<String, Object>> camMatches = findCameraRefresh(mem, listing, fm, decomp, imageBase);
            report.put("cobra_camera_refresh", camMatches);

            Map<String, Object> stationOpt = new LinkedHashMap<>();
            List<Map<String, Object>> storeMatches = findStationOptStore(mem, listing, fm, decomp, imageBase);
            List<Map<String, Object>> rigMatches = findStationOptRigVeto(listing, fm, decomp, imageBase);
            stationOpt.put("kStoreHookRva", storeMatches);
            stationOpt.put("kRigVetoHookRva", rigMatches);
            stationOpt.put("kProducerBVetoRvas", verifyKnownRvaList(mem, fm, imageBase, KNOWN_PRODUCER_B_RVAS, null));
            stationOpt.put("kPadReaderRvas", verifyKnownRvaList(mem, fm, imageBase, KNOWN_PAD_READER_RVAS, PAD_PROLOGUE_PIN));
            report.put("station_opt", stationOpt);

            writeJsonFile(outPath, report);

            println("EDPE Ghidra offset scan complete -> " + outPath);
            println("  Camera refresh candidates: " + camMatches.size() + " (" + joinRvas(camMatches) + ")");
            println("  StationOpt store candidates: " + storeMatches.size() + " (" + joinRvas(storeMatches) + ")");
            println("  StationOpt rig-veto candidates: " + rigMatches.size() + " (" + joinRvas(rigMatches) + ")");
        }
        finally {
            decomp.dispose();
        }
    }

    private int[] readBytes(Memory mem, Address addr, int count) {
        int[] out = new int[count];
        for (int i = 0; i < count; i++) {
            try {
                out[i] = mem.getByte(addr.add(i)) & 0xFF;
            }
            catch (Exception e) {
                return null;
            }
        }
        return out;
    }

    private Long readU32(Memory mem, Address addr) {
        int[] b = readBytes(mem, addr, 4);
        if (b == null) {
            return null;
        }
        return ((long) b[0])
            | (((long) b[1]) << 8)
            | (((long) b[2]) << 16)
            | (((long) b[3]) << 24);
    }

    private String formatHexBytes(int[] bytes) {
        if (bytes == null || bytes.length == 0) {
            return "";
        }
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < bytes.length; i++) {
            if (i > 0) {
                sb.append(", ");
            }
            sb.append(String.format("0x%02X", bytes[i]));
        }
        return sb.toString();
    }

    private boolean isValidCameraPrologue(int[] bytes) {
        if (bytes == null || bytes.length < 2) {
            return false;
        }
        int b0 = bytes[0];
        int b1 = bytes[1];
        if (b0 == 0x48 && (b1 == 0x89 || b1 == 0x83 || b1 == 0x8B || b1 == 0x81 || b1 == 0x85)) {
            return true;
        }
        if (b0 == 0x40 && b1 >= 0x50 && b1 <= 0x57) {
            return true;
        }
        return b0 == 0x4C && (b1 == 0x8B || b1 == 0x89);
    }

    private Map<Long, DispHit> collectFuncDisplacements(Listing listing, Function func, int maxInsns) {
        Address entry = func.getEntryPoint();
        Map<Long, DispHit> found = new HashMap<>();
        InstructionIterator it = listing.getInstructions(func.getBody(), true);
        int count = 0;
        while (it.hasNext() && count < maxInsns) {
            Instruction insn = it.next();
            count++;
            String text = insn.toString();
            long relOff = insn.getAddress().subtract(entry);
            Matcher m = HEX_DISP_RE.matcher(text);
            while (m.find()) {
                try {
                    long val = Long.parseUnsignedLong(m.group(1), 16);
                    if (!found.containsKey(val)) {
                        found.put(val, new DispHit(relOff, text));
                    }
                }
                catch (NumberFormatException ignored) {
                    // Ignore huge immediates
                }
            }
        }
        return found;
    }

    private Map<String, Object> inspectPdataUnwind(Memory mem, Address imageBase, long rva) {
        Map<String, Object> out = new LinkedHashMap<>();
        Long peOff = readU32(mem, imageBase.add(0x3C));
        if (peOff == null) {
            out.put("error", "unreadable_pe_header");
            return out;
        }
        Long magic = readU32(mem, imageBase.add(peOff));
        if (magic == null || magic != 0x00004550L) {
            out.put("error", "invalid_pe_signature");
            return out;
        }

        // PE32+ OptionalHeader starts at peOff + 24; Exception Directory (index 3) at +136
        Long excRva = readU32(mem, imageBase.add(peOff + 24 + 136));
        Long excSize = readU32(mem, imageBase.add(peOff + 24 + 140));
        if (excRva == null || excSize == null || excRva == 0 || excSize == 0) {
            out.put("error", "no_pdata_directory");
            return out;
        }

        long numEntries = excSize / 12L;
        long lo = 0;
        long hi = numEntries - 1;
        long foundIdx = -1;
        long beginRva = 0;
        long endRva = 0;

        while (lo <= hi) {
            long mid = (lo + hi) >>> 1;
            Address entAddr = imageBase.add(excRva + mid * 12L);
            Long b = readU32(mem, entAddr);
            Long e = readU32(mem, entAddr.add(4));
            if (b == null || e == null) {
                out.put("error", "pdata_read_failed");
                return out;
            }
            if (rva < b) {
                hi = mid - 1;
            }
            else if (rva >= e) {
                lo = mid + 1;
            }
            else {
                foundIdx = mid;
                beginRva = b;
                endRva = e;
                break;
            }
        }

        if (foundIdx < 0) {
            out.put("exact_entry", false);
            out.put("error", "rva_not_in_pdata");
            return out;
        }

        // Walk contiguous MSVC shrink-wrapped UNW_FLAG_CHAININFO (0x4) chunks
        long curEnd = endRva;
        int chainedChunks = 0;
        for (int step = 1; step <= 16; step++) {
            long idx = foundIdx + step;
            if (idx >= numEntries) {
                break;
            }
            Address entAddr = imageBase.add(excRva + idx * 12L);
            Long nb = readU32(mem, entAddr);
            Long ne = readU32(mem, entAddr.add(4));
            Long nu = readU32(mem, entAddr.add(8));
            if (nb == null || ne == null || nu == null || nb != curEnd || ne <= nb) {
                break;
            }
            Long hdr = readU32(mem, imageBase.add(nu));
            if (hdr == null) {
                break;
            }
            int flags = (int) ((hdr & 0xFFL) >> 3);
            if ((flags & 0x4) == 0) {
                break;
            }
            int countCodes = (int) ((hdr >> 16) & 0xFFL);
            int alignedCodes = (countCodes + 1) & ~1;
            long chainOff = 4L + alignedCodes * 2L;
            Long parentBegin = readU32(mem, imageBase.add(nu + chainOff));
            if (parentBegin == null || parentBegin != beginRva) {
                break;
            }
            curEnd = ne;
            chainedChunks++;
        }

        out.put("exact_entry", beginRva == rva);
        out.put("pdata_begin", hex(beginRva));
        out.put("pdata_end", hex(endRva));
        out.put("chained_end", hex(curEnd));
        out.put("chained_chunks", chainedChunks);
        out.put("primary_span", endRva - beginRva);
        out.put("total_chained_span", curEnd - beginRva);
        return out;
    }

    private Map<String, Object> decompileSignatureInfo(DecompInterface decomp, Function func) {
        Map<String, Object> out = new LinkedHashMap<>();
        DecompileResults res = decomp.decompileFunction(func, 15, monitor);
        if (res == null || !res.decompileCompleted()) {
            out.put("decompiled", false);
            return out;
        }
        HighFunction hf = res.getHighFunction();
        if (hf == null) {
            out.put("decompiled", false);
            return out;
        }
        FunctionPrototype proto = hf.getFunctionPrototype();
        List<Map<String, Object>> params = new ArrayList<>();
        for (int i = 0; i < proto.getNumParams(); i++) {
            HighSymbol p = proto.getParam(i);
            Map<String, Object> pm = new LinkedHashMap<>();
            pm.put("index", i);
            pm.put("name", p.getName());
            pm.put("type", String.valueOf(p.getDataType()));
            pm.put("storage", p.getStorage() != null ? p.getStorage().toString() : "unknown");
            params.add(pm);
        }
        String cCode = (res.getDecompiledFunction() != null) ? res.getDecompiledFunction().getC() : "";
        out.put("decompiled", true);
        out.put("signature", func.getPrototypeString(false, false));
        out.put("params", params);
        out.put("c_code", cCode);
        return out;
    }

    @SuppressWarnings("unchecked")
    private Map<String, Object> detectCameraParam(String cCode, List<Map<String, Object>> params) {
        if (cCode == null || cCode.isEmpty() || params == null) {
            return null;
        }
        for (Map<String, Object> p : params) {
            String pname = String.valueOf(p.get("name"));
            int idx = ((Number) p.get("index")).intValue();
            Pattern p1 = Pattern.compile("\\b" + Pattern.quote(pname) + "\\s*\\+\\s*0x250\\b");
            Pattern p2 = Pattern.compile("\\bparam_" + (idx + 1) + "\\s*\\+\\s*0x250\\b");
            if (p1.matcher(cCode).find() || p2.matcher(cCode).find()) {
                return p;
            }
        }
        return null;
    }

    @SuppressWarnings("unchecked")
    private Map<String, Object> analyzeCameraCandidate(
            Memory mem, Listing listing, DecompInterface decomp, Address imageBase,
            Function func, String sourceTag) {
        Address entry = func.getEntryPoint();
        long rva = entry.subtract(imageBase);
        int[] prologue = readBytes(mem, entry, 16);
        Map<Long, DispHit> disps = collectFuncDisplacements(listing, func, 600);
        boolean hasFlags = disps.containsKey(CAMERA_FLAGS_OFFSET);

        List<Long> hitList = new ArrayList<>();
        for (Long off : CAMERA_BOUND_OFFSETS) {
            if (disps.containsKey(off)) {
                hitList.add(off);
            }
        }
        Collections.sort(hitList);
        List<String> boundHits = new ArrayList<>();
        for (Long off : hitList) {
            boundHits.add(hex(off));
        }

        Map<String, Object> decompInfo = decompileSignatureInfo(decomp, func);
        List<Map<String, Object>> params = (List<Map<String, Object>>) decompInfo.getOrDefault("params", Collections.emptyList());
        String cCode = (String) decompInfo.getOrDefault("c_code", "");

        Map<String, Object> out = new LinkedHashMap<>();
        out.put("rva", hex(rva));
        out.put("name", func.getName());
        out.put("source", sourceTag);
        out.put("prologue_ok", isValidCameraPrologue(prologue));
        out.put("prologue_hex", formatHexBytes(prologue));
        out.put("has_flags_0x250", hasFlags);
        out.put("bound_offset_hits", boundHits);
        out.put("camera_param", detectCameraParam(cCode, params));
        out.put("params", params);
        out.put("pdata", inspectPdataUnwind(mem, imageBase, rva));
        return out;
    }

    private List<Map<String, Object>> findCameraRefresh(
            Memory mem, Listing listing, FunctionManager fm, DecompInterface decomp, Address imageBase) {
        for (long rva : KNOWN_CAMERA_REFRESH_RVAS) {
            Function func = fm.getFunctionAt(imageBase.add(rva));
            if (func == null) {
                continue;
            }
            Map<String, Object> info = analyzeCameraCandidate(mem, listing, decomp, imageBase, func, "known_rva");
            @SuppressWarnings("unchecked")
            List<String> bounds = (List<String>) info.get("bound_offset_hits");
            if (Boolean.TRUE.equals(info.get("prologue_ok"))
                    && Boolean.TRUE.equals(info.get("has_flags_0x250"))
                    && bounds.size() >= 2) {
                return Collections.singletonList(info);
            }
        }

        List<Map<String, Object>> matches = new ArrayList<>();
        FunctionIterator it = fm.getFunctions(true);
        while (it.hasNext() && !monitor.isCancelled()) {
            Function func = it.next();
            int[] prologue = readBytes(mem, func.getEntryPoint(), 2);
            if (!isValidCameraPrologue(prologue)) {
                continue;
            }
            Map<Long, DispHit> disps = collectFuncDisplacements(listing, func, 400);
            if (!disps.containsKey(CAMERA_FLAGS_OFFSET) || !disps.containsKey(0x260L)) {
                continue;
            }
            int boundCount = 0;
            for (Long off : CAMERA_BOUND_OFFSETS) {
                if (disps.containsKey(off)) {
                    boundCount++;
                }
            }
            if (boundCount >= 3) {
                matches.add(analyzeCameraCandidate(mem, listing, decomp, imageBase, func, "structural_scan"));
                if (matches.size() >= 5) {
                    break;
                }
            }
        }
        return matches;
    }

    private Map<String, Object> analyzeStoreCandidate(
            Memory mem, Listing listing, DecompInterface decomp, Address imageBase,
            Function func, String sourceTag) {
        Address entry = func.getEntryPoint();
        long rva = entry.subtract(imageBase);
        int[] prologue = readBytes(mem, entry, STORE_PROLOGUE_LEN);
        Map<Long, DispHit> disps = collectFuncDisplacements(listing, func, 900);
        Map<String, Object> decompInfo = decompileSignatureInfo(decomp, func);

        Map<String, Object> witnesses = new LinkedHashMap<>();
        putWitness(witnesses, "kStoreWitnessNode18Off", disps.get(0x18L));
        putWitness(witnesses, "kStoreWitnessViewMask208Off", disps.get(0x208L));
        putWitness(witnesses, "kStoreWitnessAdmitted234Off", disps.get(0x234L));

        InstructionIterator it = listing.getInstructions(func.getBody(), true);
        int seen = 0;
        while (it.hasNext() && seen < 40) {
            Instruction insn = it.next();
            seen++;
            String txt = insn.toString();
            if ((txt.contains("RBP + 0x") || txt.contains("RSP + 0x")) && txt.contains("MOV ")) {
                long rel = insn.getAddress().subtract(entry);
                if (rel >= 0x18L) {
                    putWitness(witnesses, "kStoreWitnessArg5Off_candidate", new DispHit(rel, txt));
                    break;
                }
            }
        }

        Map<String, Object> out = new LinkedHashMap<>();
        out.put("rva", hex(rva));
        out.put("name", func.getName());
        out.put("source", sourceTag);
        out.put("prologue_pin", formatHexBytes(prologue));
        out.put("witnesses", witnesses);
        out.put("params", decompInfo.getOrDefault("params", Collections.emptyList()));
        return out;
    }

    private void putWitness(Map<String, Object> map, String key, DispHit hit) {
        if (hit == null) {
            return;
        }
        Map<String, Object> w = new LinkedHashMap<>();
        w.put("rel_offset", hex(hit.relOffset));
        w.put("insn", hit.insn);
        map.put(key, w);
    }

    private List<Map<String, Object>> findStationOptStore(
            Memory mem, Listing listing, FunctionManager fm, DecompInterface decomp, Address imageBase) {
        for (long rva : KNOWN_STORE_RVAS) {
            Function func = fm.getFunctionAt(imageBase.add(rva));
            if (func != null) {
                Map<Long, DispHit> disps = collectFuncDisplacements(listing, func, 900);
                if (disps.keySet().containsAll(STORE_REQUIRED_OFFSETS)) {
                    return Collections.singletonList(
                        analyzeStoreCandidate(mem, listing, decomp, imageBase, func, "known_rva")
                    );
                }
            }
        }

        List<Map<String, Object>> matches = new ArrayList<>();
        FunctionIterator it = fm.getFunctions(true);
        while (it.hasNext() && !monitor.isCancelled()) {
            Function func = it.next();
            Map<Long, DispHit> disps = collectFuncDisplacements(listing, func, 700);
            if (disps.keySet().containsAll(STORE_REQUIRED_OFFSETS)) {
                matches.add(analyzeStoreCandidate(mem, listing, decomp, imageBase, func, "structural_scan"));
                if (matches.size() >= 5) {
                    break;
                }
            }
        }
        return matches;
    }

    private Map<String, Object> buildRigVetoReport(
            DecompInterface decomp, Address imageBase, Function func, String sourceTag, Map<Long, DispHit> disps) {
        long rva = func.getEntryPoint().subtract(imageBase);
        Map<String, Object> decompInfo = decompileSignatureInfo(decomp, func);

        Map<String, Object> hits = new LinkedHashMap<>();
        List<Long> sorted = new ArrayList<>(RIG_VETO_REQUIRED_OFFSETS);
        Collections.sort(sorted);
        for (Long off : sorted) {
            DispHit h = disps.get(off);
            if (h != null) {
                hits.put(hex(off), hex(h.relOffset));
            }
        }

        Map<String, Object> out = new LinkedHashMap<>();
        out.put("rva", hex(rva));
        out.put("name", func.getName());
        out.put("source", sourceTag);
        out.put("offset_hits", hits);
        out.put("params", decompInfo.getOrDefault("params", Collections.emptyList()));
        return out;
    }

    private List<Map<String, Object>> findStationOptRigVeto(
            Listing listing, FunctionManager fm, DecompInterface decomp, Address imageBase) {
        for (long rva : KNOWN_RIG_VETO_RVAS) {
            Function func = fm.getFunctionAt(imageBase.add(rva));
            if (func != null) {
                Map<Long, DispHit> disps = collectFuncDisplacements(listing, func, 500);
                if (disps.keySet().containsAll(RIG_VETO_REQUIRED_OFFSETS)) {
                    return Collections.singletonList(
                        buildRigVetoReport(decomp, imageBase, func, "known_rva", disps)
                    );
                }
            }
        }

        List<Map<String, Object>> matches = new ArrayList<>();
        FunctionIterator it = fm.getFunctions(true);
        while (it.hasNext() && !monitor.isCancelled()) {
            Function func = it.next();
            Map<Long, DispHit> disps = collectFuncDisplacements(listing, func, 400);
            if (disps.keySet().containsAll(RIG_VETO_REQUIRED_OFFSETS)) {
                matches.add(buildRigVetoReport(decomp, imageBase, func, "structural_scan", disps));
                if (matches.size() >= 5) {
                    break;
                }
            }
        }
        return matches;
    }

    private List<Map<String, Object>> verifyKnownRvaList(
            Memory mem, FunctionManager fm, Address imageBase, long[] rvas, int[] expectedPrologue) {
        List<Map<String, Object>> results = new ArrayList<>();
        int readLen = (expectedPrologue != null) ? expectedPrologue.length : 8;
        for (long rva : rvas) {
            Address addr = imageBase.add(rva);
            Function func = fm.getFunctionAt(addr);
            int[] raw = readBytes(mem, addr, readLen);
            Boolean pinMatch = (expectedPrologue != null && raw != null)
                ? Arrays.equals(raw, expectedPrologue)
                : null;

            Map<String, Object> item = new LinkedHashMap<>();
            item.put("rva", hex(rva));
            item.put("exists", func != null);
            item.put("name", func != null ? func.getName() : null);
            item.put("prologue_hex", formatHexBytes(raw));
            item.put("prologue_pin_match", pinMatch);
            results.add(item);
        }
        return results;
    }

    private static String hex(long val) {
        return String.format("0x%X", val);
    }

    private static String joinRvas(List<Map<String, Object>> list) {
        if (list == null || list.isEmpty()) {
            return "NONE";
        }
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < list.size(); i++) {
            if (i > 0) {
                sb.append(", ");
            }
            sb.append(list.get(i).get("rva"));
        }
        return sb.toString();
    }

    // Minimal zero-dependency JSON serializer so the script compiles on any Ghidra version.
    private static void writeJsonFile(String path, Object root) throws IOException {
        StringBuilder sb = new StringBuilder();
        appendJson(sb, root, 0);
        sb.append('\n');
        try (FileWriter fw = new FileWriter(path)) {
            fw.write(sb.toString());
        }
    }

    @SuppressWarnings("unchecked")
    private static void appendJson(StringBuilder sb, Object val, int indent) {
        if (val == null) {
            sb.append("null");
        }
        else if (val instanceof Boolean || val instanceof Number) {
            sb.append(val.toString());
        }
        else if (val instanceof String) {
            appendJsonString(sb, (String) val);
        }
        else if (val instanceof Map) {
            Map<String, Object> m = (Map<String, Object>) val;
            if (m.isEmpty()) {
                sb.append("{}");
                return;
            }
            sb.append("{\n");
            int i = 0;
            for (Map.Entry<String, Object> e : m.entrySet()) {
                if (i++ > 0) {
                    sb.append(",\n");
                }
                indent(sb, indent + 2);
                appendJsonString(sb, e.getKey());
                sb.append(": ");
                appendJson(sb, e.getValue(), indent + 2);
            }
            sb.append('\n');
            indent(sb, indent);
            sb.append('}');
        }
        else if (val instanceof List) {
            List<Object> list = (List<Object>) val;
            if (list.isEmpty()) {
                sb.append("[]");
                return;
            }
            sb.append("[\n");
            for (int i = 0; i < list.size(); i++) {
                if (i > 0) {
                    sb.append(",\n");
                }
                indent(sb, indent + 2);
                appendJson(sb, list.get(i), indent + 2);
            }
            sb.append('\n');
            indent(sb, indent);
            sb.append(']');
        }
        else {
            appendJsonString(sb, val.toString());
        }
    }

    private static void appendJsonString(StringBuilder sb, String s) {
        sb.append('"');
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            switch (c) {
                case '"':  sb.append("\\\""); break;
                case '\\': sb.append("\\\\"); break;
                case '\b': sb.append("\\b"); break;
                case '\f': sb.append("\\f"); break;
                case '\n': sb.append("\\n"); break;
                case '\r': sb.append("\\r"); break;
                case '\t': sb.append("\\t"); break;
                default:
                    if (c < 0x20) {
                        sb.append(String.format("\\u%04x", (int) c));
                    }
                    else {
                        sb.append(c);
                    }
            }
        }
        sb.append('"');
    }

    private static void indent(StringBuilder sb, int spaces) {
        for (int i = 0; i < spaces; i++) {
            sb.append(' ');
        }
    }
}