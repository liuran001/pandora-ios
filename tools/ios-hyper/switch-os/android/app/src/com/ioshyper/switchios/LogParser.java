package com.ioshyper.switchios;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.regex.Pattern;

/*
 * Fast streaming decoder & category classifier for ios-hyper boot_b ring logs.
 */
public class LogParser {
    public static final String[] CAT_NAMES_ZH = new String[]{
        "摘要", "充电", "电量/温控", "Wi-Fi/蜂窝", "通话/音频", "相机/GPU", "崩溃/错误", "全文末尾"
    };
    public static final String[] CAT_NAMES_EN = new String[]{
        "Summary", "Charging", "Battery", "Wi-Fi/Cell", "Calls/Audio", "Camera/GPU", "Crashes", "Tail"
    };

    public static String[] catNames(boolean isZh) {
        return isZh ? CAT_NAMES_ZH : CAT_NAMES_EN;
    }

    private static final Pattern PAT_CHG = Pattern.compile(
        "(soccp: fastchg:|soccp: chg_hist|^\\s*(\\[[\\s0-9.]+\\]:\\s*)?H\\d+:|QC9V|QC12|cp2to1|prep_2to1|nu1671|sc8585|usb_diag|pd_caps|pdo\\d|wls_clr|clr_int)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_BATT = Pattern.compile(
        "(bq27z561:|vbat:|hakios: battery|thermal:|cputop: 30 s:|battmgr:)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_NET = Pattern.compile(
        "(wifid\\[|nw: pk:|Peach|maxbw|160MHz|mpss:|imsa|cellular|SIM\\s?[12]|ICCID)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_CALL = Pattern.compile(
        "(InCallService|hakios-calls|MobilePhone|HakiosAudio|audio_plugin|ics:|IDSDaemon)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_CAM = Pattern.compile(
        "(camera|gpu2-vk|device lost|0xe00002d8|HakiosMetal|backboardd.*error|cam3a|MiniIOMobileFramebuffer.*err)",
        Pattern.CASE_INSENSITIVE
    );
    private static final Pattern PAT_ERR = Pattern.compile(
        "(hakios: crash|signal 11|SIGKILL|panic|fatal|device lost|0xe00002d8|SEGFAULT|abort)",
        Pattern.CASE_INSENSITIVE
    );

    public static class ParsedLog {
        public final List<String> lines;
        public final int totalBytes;
        public final boolean hasMagic;
        public final int chgCount;
        public final int battCount;
        public final int netCount;
        public final int callCount;
        public final int camCount;
        public final int errCount;
        public final String lastHist;
        public final String lastBq;
        public final String lastCpu;
        public final String lastFastchg;

        public ParsedLog(List<String> lines, int totalBytes, boolean hasMagic,
                         int chgCount, int battCount, int netCount, int callCount,
                         int camCount, int errCount,
                         String lastHist, String lastBq, String lastCpu, String lastFastchg) {
            this.lines = lines;
            this.totalBytes = totalBytes;
            this.hasMagic = hasMagic;
            this.chgCount = chgCount;
            this.battCount = battCount;
            this.netCount = netCount;
            this.callCount = callCount;
            this.camCount = camCount;
            this.errCount = errCount;
            this.lastHist = lastHist;
            this.lastBq = lastBq;
            this.lastCpu = lastCpu;
            this.lastFastchg = lastFastchg;
        }
    }

    public static ParsedLog parse(File binFile) throws IOException {
        byte[] raw = new byte[(int) Math.min(binFile.length(), 4 * 1024 * 1024)];
        int n = 0;
        try (FileInputStream fis = new FileInputStream(binFile)) {
            int off = 0;
            while (off < raw.length) {
                int r = fis.read(raw, off, raw.length - off);
                if (r <= 0) break;
                off += r;
            }
            n = off;
        }
        boolean hasMagic = false;
        if (n >= 8) {
            String head = new String(raw, 0, 8);
            hasMagic = head.startsWith("IOSHLOG");
        }
        StringBuilder sb = new StringBuilder(n / 2);
        boolean inEsc = false;
        for (int i = 0; i < n; i++) {
            int b = raw[i] & 0xff;
            if (inEsc) {
                if ((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z')) inEsc = false;
                continue;
            }
            if (b == 0x1b) {
                inEsc = true;
                continue;
            }
            if ((b >= 32 && b < 127) || b == 9 || b == 10) {
                sb.append((char) b);
            }
        }
        String[] arr = sb.toString().split("\n");
        List<String> lines = new ArrayList<>(arr.length);
        int chg = 0, batt = 0, net = 0, call = 0, cam = 0, err = 0;
        int lastHistIdx = -1;
        String lastBq = "", lastCpu = "", lastFastchg = "";
        for (int i = 0; i < arr.length; i++) {
            String line = arr[i];
            if (line.isEmpty()) continue;
            lines.add(line);
            int idx = lines.size() - 1;
            if (PAT_CHG.matcher(line).find()) chg++;
            if (PAT_BATT.matcher(line).find()) batt++;
            if (PAT_NET.matcher(line).find()) net++;
            if (PAT_CALL.matcher(line).find()) call++;
            if (PAT_CAM.matcher(line).find()) cam++;
            if (PAT_ERR.matcher(line).find()) err++;
            if (line.contains("soccp: chg_hist")) lastHistIdx = idx;
            if (line.contains("bq27z561:")) lastBq = line;
            if (line.contains("cputop: 30 s:")) lastCpu = line;
            if (line.contains("soccp: fastchg: r=")) lastFastchg = line;
        }
        StringBuilder histBuf = new StringBuilder();
        if (lastHistIdx >= 0) {
            histBuf.append(lines.get(lastHistIdx)).append('\n');
            for (int j = lastHistIdx + 1; j < lines.size() && j <= lastHistIdx + 26; j++) {
                String s = lines.get(j);
                if (s.contains("  H") && s.contains(": ")) {
                    histBuf.append(s).append('\n');
                } else {
                    break;
                }
            }
        }
        return new ParsedLog(lines, n, hasMagic, chg, batt, net, call, cam, err,
            histBuf.toString().trim(), lastBq, lastCpu, lastFastchg);
    }

    public static String formatCategory(ParsedLog p, int cat, String hyperFg, boolean isZh) {
        if (p == null) {
            return isZh ? "请先点击「提取最新日志」。" : "Tap \"Extract Latest Log\" first.";
        }
        String[] names = catNames(isZh);
        StringBuilder out = new StringBuilder();
        if (cat == 0) {
            out.append(isZh ? "═══ 日志摘要 ═══\n" : "═══ Log Summary ═══\n");
            if (isZh) {
                out.append("原始大小: ").append(p.totalBytes / 1024).append(" KB  |  有效行数: ").append(p.lines.size())
                   .append("  |  IOSHLOG魔数: ").append(p.hasMagic ? "✓ 有效" : "✗ 未找到").append('\n');
                out.append("分类命中: 充电 ").append(p.chgCount)
                   .append(" | 电量/温控 ").append(p.battCount)
                   .append(" | Wi-Fi/蜂窝 ").append(p.netCount)
                   .append(" | 通话/音频 ").append(p.callCount)
                   .append(" | 相机/GPU ").append(p.camCount)
                   .append(" | 崩溃/错误 ").append(p.errCount).append("\n\n");
            } else {
                out.append("Raw size: ").append(p.totalBytes / 1024).append(" KB  |  Lines: ").append(p.lines.size())
                   .append("  |  IOSHLOG magic: ").append(p.hasMagic ? "✓ OK" : "✗ Missing").append('\n');
                out.append("Hits: Charging ").append(p.chgCount)
                   .append(" | Battery ").append(p.battCount)
                   .append(" | Wi-Fi/Cell ").append(p.netCount)
                   .append(" | Calls ").append(p.callCount)
                   .append(" | Cam/GPU ").append(p.camCount)
                   .append(" | Crashes ").append(p.errCount).append("\n\n");
            }
            if (!p.lastBq.isEmpty()) {
                out.append(isZh ? "【iOS 末尾电量计】\n" : "[iOS Fuel Gauge (last)]\n").append(p.lastBq).append("\n\n");
            }
            if (hyperFg != null && !hyperFg.isEmpty()) {
                out.append(isZh ? "【HyperOS 当前电量计】\n" : "[HyperOS Fuel Gauge (now)]\n").append(hyperFg.trim()).append("\n\n");
            }
            if (!p.lastFastchg.isEmpty()) {
                out.append(isZh ? "【最新快充状态】\n" : "[Latest Fastchg]\n").append(p.lastFastchg).append("\n\n");
            }
            if (!p.lastCpu.isEmpty()) {
                out.append(isZh ? "【最新 CPU 负载】\n" : "[Latest CPU Load]\n").append(p.lastCpu).append("\n\n");
            }
            if (!p.lastHist.isEmpty()) {
                out.append(isZh ? "【最新 chg_hist 事件环】\n" : "[Latest chg_hist Ring]\n").append(p.lastHist).append('\n');
            }
            return out.toString();
        }
        if (cat == 7) {
            int start = Math.max(0, p.lines.size() - 250);
            int count = p.lines.size() - start;
            out.append(isZh ? "═══ 日志末尾 " + count + " 行 ═══\n" : "═══ Last " + count + " Lines ═══\n");
            for (int i = start; i < p.lines.size(); i++) {
                out.append(p.lines.get(i)).append('\n');
            }
            return out.toString();
        }
        Pattern pat;
        switch (cat) {
            case 1: pat = PAT_CHG; break;
            case 2: pat = PAT_BATT; break;
            case 3: pat = PAT_NET; break;
            case 4: pat = PAT_CALL; break;
            case 5: pat = PAT_CAM; break;
            case 6: pat = PAT_ERR; break;
            default: pat = PAT_CHG;
        }
        if (cat == 2 && hyperFg != null && !hyperFg.isEmpty()) {
            out.append(isZh ? "【HyperOS 实时电量计】\n" : "[HyperOS Live Fuel Gauge]\n")
               .append(hyperFg.trim()).append("\n────────────────\n");
        }
        int maxLines = 320;
        List<String> matched = new ArrayList<>();
        for (String l : p.lines) {
            if (pat.matcher(l).find()) {
                matched.add(l);
            }
        }
        int start = Math.max(0, matched.size() - maxLines);
        if (isZh) {
            out.append("═══ ").append(names[cat]).append("（共 ").append(matched.size()).append(" 行");
            if (start > 0) out.append("，显示最新 ").append(maxLines).append(" 行");
            out.append("）═══\n");
        } else {
            out.append("═══ ").append(names[cat]).append(" (").append(matched.size()).append(" lines");
            if (start > 0) out.append(", showing last ").append(maxLines);
            out.append(") ═══\n");
        }
        for (int i = start; i < matched.size(); i++) {
            out.append(matched.get(i)).append('\n');
        }
        return out.toString();
    }
}
