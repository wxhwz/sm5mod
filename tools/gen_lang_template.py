#!/usr/bin/env python3
"""
tools/gen_lang_template.py - _sm5mod i18n Key Extractor, Validator & Offline Pinyin Indexer

Scans src/**/*.c for:
  - All sm5_param_t definitions (section, key, label, tooltip, enum_names[])
  - All ui_i18n_ui("key", "fallback") calls
  - All 35 stage names from src/gfx/stage_profile.c

Commands:
  python tools/gen_lang_template.py --summary
  python tools/gen_lang_template.py --gen-template
  python tools/gen_lang_template.py --gen-en
  python tools/gen_lang_template.py --gen-pinyin config/lang/zh-CN.ini
  python tools/gen_lang_template.py --check [config/lang/*.ini ...]
"""
from __future__ import annotations

import argparse
import os
import re
import sys
from collections import OrderedDict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Tuple


ROOT = Path(__file__).resolve().parent.parent
SRC_DIR = ROOT / "src"
LANG_DIR = ROOT / "config" / "lang"


@dataclass
class ParamInfo:
    section: str
    key: str
    label: str
    tooltip: str
    param_type: str
    enum_names: List[str] = field(default_factory=list)
    source_file: str = ""


def strip_c_comments(text: str) -> str:
    """Remove C /* ... */ and // ... comments while preserving string literals."""
    out: List[str] = []
    i = 0
    n = len(text)
    in_str = False
    in_chr = False
    while i < n:
        c = text[i]
        if in_str:
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if c == '"':
                in_str = False
            i += 1
        elif in_chr:
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if c == "'":
                in_chr = False
            i += 1
        else:
            if c == '"':
                in_str = True
                out.append(c)
                i += 1
            elif c == "'":
                in_chr = True
                out.append(c)
                i += 1
            elif c == "/" and i + 1 < n and text[i + 1] == "/":
                i += 2
                while i < n and text[i] != "\n":
                    i += 1
            elif c == "/" and i + 1 < n and text[i + 1] == "*":
                i += 2
                while i + 1 < n and not (text[i] == "*" and text[i + 1] == "/"):
                    if text[i] == "\n":
                        out.append("\n")
                    i += 1
                i += 2
            else:
                out.append(c)
                i += 1
    return "".join(out)


def unescape_c_string(s: str) -> str:
    """Decode adjacent C string literals into a Python UTF-8 string."""
    parts = re.findall(r'"((?:\\.|[^"\\])*)"', s)
    if not parts:
        return ""
    raw = "".join(parts)
    out = bytearray()
    i = 0
    n = len(raw)
    while i < n:
        if raw[i] == "\\" and i + 1 < n:
            nx = raw[i + 1]
            if nx == "x":
                m = re.match(r"x([0-9a-fA-F]{1,2})", raw[i + 1 :])
                if m:
                    out.append(int(m.group(1), 16))
                    i += 1 + len(m.group(0))
                    continue
            elif nx == "n":
                out.extend(b"\n")
                i += 2
                continue
            elif nx == "t":
                out.extend(b"\t")
                i += 2
                continue
            elif nx == '"':
                out.extend(b'"')
                i += 2
                continue
            elif nx == "\\":
                out.extend(b"\\")
                i += 2
                continue
            else:
                out.extend(nx.encode("utf-8"))
                i += 2
                continue
        out.extend(raw[i].encode("utf-8"))
        i += 1
    return out.decode("utf-8", errors="replace")


def split_top_level_commas(expr: str) -> List[str]:
    fields: List[str] = []
    cur: List[str] = []
    depth = 0
    in_str = False
    in_chr = False
    i = 0
    n = len(expr)
    while i < n:
        c = expr[i]
        if in_str:
            cur.append(c)
            if c == "\\" and i + 1 < n:
                cur.append(expr[i + 1])
                i += 2
                continue
            if c == '"':
                in_str = False
        elif in_chr:
            cur.append(c)
            if c == "\\" and i + 1 < n:
                cur.append(expr[i + 1])
                i += 2
                continue
            if c == "'":
                in_chr = False
        else:
            if c == '"':
                in_str = True
                cur.append(c)
            elif c == "'":
                in_chr = True
                cur.append(c)
            elif c in "([{":
                depth += 1
                cur.append(c)
            elif c in ")]}":
                depth -= 1
                cur.append(c)
            elif c == "," and depth == 0:
                fields.append("".join(cur).strip())
                cur = []
                i += 1
                continue
            else:
                cur.append(c)
        i += 1
    tail = "".join(cur).strip()
    if tail:
        fields.append(tail)
    return fields


def find_matching_brace(text: str, open_pos: int) -> int:
    depth = 0
    in_str = False
    in_chr = False
    i = open_pos
    n = len(text)
    while i < n:
        c = text[i]
        if in_str:
            if c == "\\" and i + 1 < n:
                i += 2
                continue
            if c == '"':
                in_str = False
        elif in_chr:
            if c == "\\" and i + 1 < n:
                i += 2
                continue
            if c == "'":
                in_chr = False
        else:
            if c == '"':
                in_str = True
            elif c == "'":
                in_chr = True
            elif c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
                if depth == 0:
                    return i
        i += 1
    return -1


def parse_enum_arrays(clean_c: str) -> Dict[str, List[str]]:
    arrays: Dict[str, List[str]] = {}
    pat = re.compile(
        r"const\s+char\s*\*\s*(?:const\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*\[\s*[^\]]*\s*\]\s*=\s*\{"
    )
    for m in pat.finditer(clean_c):
        name = m.group(1)
        end = find_matching_brace(clean_c, m.end() - 1)
        if end < 0:
            continue
        body = clean_c[m.end() : end]
        items = split_top_level_commas(body)
        vals = [unescape_c_string(it) for it in items if '"' in it]
        if vals:
            arrays[name] = vals
    return arrays


def parse_param_entry(entry_str: str, enum_arrays: Dict[str, List[str]], rel_src: str) -> Optional[ParamInfo]:
    fields = split_top_level_commas(entry_str)
    if not fields:
        return None

    # Designated initializer format: { .section = "...", .key = "...", ... }
    if any(re.match(r"^\.[A-Za-z_][A-Za-z0-9_]*\s*=", f) for f in fields):
        kv: Dict[str, str] = {}
        for f in fields:
            m = re.match(r"^\.([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.*)$", f, re.S)
            if m:
                kv[m.group(1)] = m.group(2).strip()
        sec = unescape_c_string(kv.get("section", ""))
        key = unescape_c_string(kv.get("key", ""))
        if not sec or not key:
            return None
        flags = kv.get("flags", "")
        if "SM5_PF_HIDDEN" in flags:
            return None
        label = unescape_c_string(kv.get("label", "")) or key
        tip = unescape_c_string(kv.get("tooltip", ""))
        ptype = kv.get("type", "SM5_PARAM_INT").strip()
        enum_ref = kv.get("enum_names", "").strip()
        enum_list = enum_arrays.get(enum_ref, [])
        return ParamInfo(
            section=sec,
            key=key,
            label=label,
            tooltip=tip,
            param_type=ptype,
            enum_names=enum_list,
            source_file=rel_src,
        )

    # Positional initializer format
    if len(fields) >= 17 and '"' in fields[0] and '"' in fields[1]:
        sec = unescape_c_string(fields[0])
        key = unescape_c_string(fields[1])
        label = unescape_c_string(fields[3]) if '"' in fields[3] else key
        tip = unescape_c_string(fields[4]) if '"' in fields[4] else ""
        ptype = fields[5].strip()
        flags = fields[7].strip()
        if "SM5_PF_HIDDEN" not in flags and sec and key:
            enum_ref = fields[15].strip()
            enum_list = enum_arrays.get(enum_ref, [])
            return ParamInfo(
                section=sec,
                key=key,
                label=label,
                tooltip=tip,
                param_type=ptype,
                enum_names=enum_list,
                source_file=rel_src,
            )
    return None


def extract_params_from_file(path: Path) -> List[ParamInfo]:
    raw = path.read_text(encoding="utf-8", errors="replace")
    clean = strip_c_comments(raw)
    enum_arrays = parse_enum_arrays(clean)
    params: List[ParamInfo] = []
    rel_src = str(path.relative_to(ROOT))

    # Match `sm5_param_t <name>[] = { ... };`
    arr_pat = re.compile(r"sm5_param_t\s+[A-Za-z_][A-Za-z0-9_]*\s*\[\s*[^\]]*\s*\]\s*=\s*\{")
    for m in arr_pat.finditer(clean):
        end = find_matching_brace(clean, m.end() - 1)
        if end < 0:
            continue
        body = clean[m.end() : end]
        i = 0
        n = len(body)
        while i < n:
            if body[i] == "{":
                e2 = find_matching_brace(body, i)
                if e2 < 0:
                    break
                item = parse_param_entry(body[i + 1 : e2], enum_arrays, rel_src)
                if item is not None:
                    params.append(item)
                i = e2 + 1
            else:
                i += 1
    return params


def extract_all_params() -> List[ParamInfo]:
    seen = set()
    all_params: List[ParamInfo] = []
    for p in sorted(SRC_DIR.rglob("*.c")):
        for item in extract_params_from_file(p):
            k = (item.section, item.key)
            if k not in seen:
                seen.add(k)
                all_params.append(item)
    return all_params


def extract_all_ui_keys() -> OrderedDict[str, str]:
    ui_keys: OrderedDict[str, str] = OrderedDict()
    # Collect static const key/fallback pairs + direct ui_i18n_ui("key", "fallback") calls
    call_pat = re.compile(r'ui_i18n_ui\s*\(\s*("(?:\\.|[^"\\])*")\s*,\s*((?:"(?:\\.|[^"\\])*"\s*)+)\)')
    for p in sorted(SRC_DIR.rglob("*.c")):
        clean = strip_c_comments(p.read_text(encoding="utf-8", errors="replace"))
        for m in call_pat.finditer(clean):
            k = unescape_c_string(m.group(1))
            v = unescape_c_string(m.group(2))
            if k and k not in ui_keys:
                ui_keys[k] = v

    # Also include k_categories and k_presets table keys from ui_overlay.c
    ov_path = SRC_DIR / "ui" / "ui_overlay.c"
    if ov_path.exists():
        clean = strip_c_comments(ov_path.read_text(encoding="utf-8", errors="replace"))
        for m in re.finditer(r'\{\s*"((?:tab|preset)\.[^"]+)"\s*,\s*"((?:\\.|[^"\\])*)"', clean):
            k, v = m.group(1), unescape_c_string('"' + m.group(2) + '"')
            if k not in ui_keys:
                ui_keys[k] = v
        # k_presets entries: { "<stem>", "preset.<stem>", "<fallback_label>", "preset.<stem>.tip", "<tip>" }
        for m in re.finditer(
            r'\{\s*"[a-z0-9_]+"\s*,\s*"(preset\.[^"]+)"\s*,\s*"((?:\\.|[^"\\])*)"\s*,\s*"(preset\.[^"]+\.tip)"\s*,\s*"((?:\\.|[^"\\])*)"',
            clean,
        ):
            k, v = m.group(1), unescape_c_string('"' + m.group(2) + '"')
            tk, tv = m.group(3), unescape_c_string('"' + m.group(4) + '"')
            if k not in ui_keys:
                ui_keys[k] = v
            if tk not in ui_keys:
                ui_keys[tk] = tv
        for m in re.finditer(r'"(preset\.[^"]+\.tip)"\s*,\s*"((?:\\.|[^"\\])*)"', clean):
            k, v = m.group(1), unescape_c_string('"' + m.group(2) + '"')
            if k not in ui_keys:
                ui_keys[k] = v
    return ui_keys


def extract_stage_names() -> List[str]:
    sp = SRC_DIR / "gfx" / "stage_profile.c"
    if not sp.exists():
        return []
    clean = strip_c_comments(sp.read_text(encoding="utf-8", errors="replace"))
    arrays = parse_enum_arrays(clean)
    return arrays.get("k_stage_names", [])


# ---- Offline Chinese Pinyin Initials Generator (Zero External Dependencies) ----
# GB2312 level-1 Chinese characters are strictly sorted by pinyin.
_GB2312_BOUNDS: List[Tuple[int, str]] = [
    (0xB0A1, "a"), (0xB0C5, "b"), (0xB2C1, "c"), (0xB4EE, "d"),
    (0xB6EA, "e"), (0xB7A2, "f"), (0xB8C1, "g"), (0xB9FE, "h"),
    (0xBBF7, "j"), (0xBFA6, "k"), (0xC0AC, "l"), (0xC2E8, "m"),
    (0xC4C3, "n"), (0xC5B6, "o"), (0xC5BE, "p"), (0xC6DA, "q"),
    (0xC8BB, "r"), (0xC8F6, "s"), (0xCBFA, "t"), (0xCDDA, "w"),
    (0xCEF4, "x"), (0xD1B9, "y"), (0xD4D1, "z"),
]

# Common Traditional -> Simplified single-char fallback for pinyin initial lookup
_T2S_MAP = str.maketrans(
    "萬與專業叢東絲丟兩嚴喪個豐臨為麗舉麼義烏樂喬習鄉書買亂爭於虧雲亞產畝親褻億僅從侖倉儀們價眾優夥會傘偉傳傷倫偽佇體餘佛作傭佩來侖側偵偶偷備傢傑傘傖儀價億優儲允元充兆先光克免兒黨蘭關興茲養內兩冊寫軍農馮冰況凍淨凄準涼凌減湊凜幾鳳凱憑擊函劉則剛創刪別判利刮到制刷券刺刻劑勁動務勛勝勞勢勤勸勻匯區醫華協單賣衛卻廠廳歷厲壓厭廁廂廈廚廄去縣參雙發變敘疊葉號司嘆籲合吉吊同名後吏吐向嚇呂嗎君吟否吧含聽啟吳吶吸吹吻吼呀呆呈告員嗚呢周味呵呼命和咎詠咨咪咬咯咱哀品哄哆哇哈哉員哥哦哨哩哪哭哮哲哺哼唁唄唆唇唉唐唔喚唧售唯唱唾啃商啊問啟啡啥啦啪嗇啤啥喂善喇喉喊喋喏喑喔喘喜喝喧喪喬單喵噴喻嗅嗆嗎嗚嗜嗟嗡嗣嗤嗷嘆嘉嘗嘛嘩嘀器噪噫噬噴噸嚀嚇嚴囉囊四回因團園困圍固國圖圓圈土聖在圩圭地場圻址均坎坐坑塊堅壇壢壩塢墳墜增墨墩壁墾壓壘壞壟士壯聲殼壺壽處備復夏夕外多夜夠夢大天太夫央失頭夷誇夾奪獎奧女奴奶奸好如妃妄妝婦媽妥妨妮妹妻姆姊始姐姑姓委姿威娃婭娘娛婁婆婚婦媒媛嫁嫂嫌嫩子孔孕字存孫學孿寧它宅宇守安宋完宏宗官宙定宛宜寶實客宣室宮憲害宴宵家容寬賓宿寂寄密富寒寓寢察寡實寧審寫寬寶寵寸對寺尋導壽將專尊小少爾尖塵尚嘗尤就屍尹尺尼盡尾尿局屁層居屆屈屋展屬山歲豈崗嵐島嶺岳岸峽峰島峻崇崎崖崩嵐嵌嶺嶼嶽川州巡工左巧巨巫差己已巴巷幣帥師希帳帕帖簾帶幀席幫常幅幕幣幫幹平年並幸幹幻幼幽廣莊慶庇床序庫應底店廟庚府龐廢度座庫庭康庸廉廊廓廖廠廚廝廟廠廢廣廳延廷建開異棄弄弊式引弗弘弛弟張彌弦弧彎弱彈強歸當錄彙形彤彥彩彬彭彰影役彼往征徑待律後徐徒得徘徊從御復循微德徵徹心必忌忍志忘忙忠快念忽忿態怎怒怕怖思怠急怨總懟恆恢恥恨恩恭息恰懇惡惱悄悉悔悟悠患悅您懸悲悶情驚惑惜惠惡惰惱想惹愁愈愉意愚愛感愧慎慈態慌慎慕慘慢慣慧慨慮慰慶慷憂憊憐憑憲憶應懂懇懈應懦懲懶懷懸懼戀戈戲成我戒或戰截戮戲戴戶房所扁扇手才扎撲扒打扔托扛扣扦執擴掃揚扭扮扯擾扳扶批扼找承技抄把抑抒抓投抖抗折撫拋搶護報披抬抱抵抹押抽拂擔拆拇拉拌拍拎拐拒拓拔拖拘拙招拜擬攏揀擁攔擰撥擇括拭拮拯拱拳拴拷拼拽拾拿持掛指按挎挑挖摯攣挪振挺挽挾捆捉捋捍捎捏捐捕撈損撿換搗捧據捶捷捺捻掀掂掃掄推掩措掰掬揀揉揍描提插揖揚換握揣揩揪揭揮援損搏搖搗搜搞搬搭搶攜攝擺搖攤摔摘摞摧摩摸摹撐撒撕撞撤撩撫撬播撮撰撲撳撻撼擂擅操擎擒擔據擠擦擬擱擲擴擺攀攏攔攘攙攜攝攢攤攪攬支收改攻放政故效敵敏救教斂敞敢散敦敬數敲整敵敷數斂斃文齋斑斗料斜斤斥斷斯新方於施旁旅旋族旗無既日旦舊旨早旬旭旱時旺昂昆昌明昏易昔星映春昨昭是顯晃晉曬曉暈晚晝晨普景晰晴晶智暫暑暖暗暢暫暮暴曆曇曉曖曠曲更書曹曼曾替最會月有朋服朗望朝期木未末本術朱朴機殺雜權條來楊傑極構析林果枝樞槍楓架柏某染柔櫃查柬柯柱柳柴標棟欄樹棲樣校核根格栽桂桃框案桌桐桑檔橋樺槳樁夢梨梭梯械梳檢棉棋棍棒棕棗棘棚棟棠森棲棵棺椅植椎椒椰楊楓業楚楷極概榜榨榮構槍樂樓標樞樣樸樹樺橋機橢橫櫻欄權次歡欣歐欲欺款欽歇歌歉歐歡止正此步武歧歲歷歸死殲殘段殺殼毀母每毒比畢毛毫氏民氣氫氧氨氮氯水永求匯漢汗污江池湯汪汰決汽沃沈沉沒沖沙溝沒澤瀝滄滬沫沮河沸油治沼沾沿況泉泊泌法泛泡波泣泥注淚泰泳瀉潑澤潔洋灑洗洛洞津洪洲活洽派流淺漿澆濁測濟瀏渾濃浙浚浦浩浪浮浴海浸塗消涉涌涎涕濤澇漣渦渙滌潤澗漲澀澱淵漸漁滲溫游灣濕潰濺滾滯滿濾濫濱灘滴漂漆漏演漠漢漣漫漬漲漸漿潑潔潘潛潤潮潰澄澆澈澎瀾澡澤澱澳激濃濁濕濟濤濫濱濺濾瀉瀋瀏瀑瀕瀘瀟瀨瀝瀟灣火滅燈灰靈災燦爐炎炒炕炙炫炮炭點煉熾爍爛烈無焦焰然煌煎煙煞煤照煮煩熄熊熏熔熙熟熱燃燈燉燒燙燜營燦燭燴爆爍爐爛爪爬爭爵父爺爽爾牆片版牌牙牛牡牢牧物牲牽特犧犯狀猶狂獨狹獅獄獵獸獻玄率玉王瑪玩環現玲玻珊珍珠班現球理琉瑣琢琳琴琵琶琼瑛瑞瑟瑰瑤瑩瑪璃環璽瓊瓜瓦瓶瓷甄甘甚甜生產用田由甲申電男甸畫暢界畏畔留畜略畢異畫番疇疊疏疑療疫瘋瘍瘓瘟瘤瘦瘡癱癮發白百的皆皇皮皺皿盆盈益監盒盔蓋盜盤盛盟目盲直相盼盾省眉看真眠眼眾睜著睛睡督睦瞄睬睹瞎瞞瞪瞬瞭瞳瞻瞼礎知矩短矮矯石礦碼砂砌砍研磚硯破砸礎碩硬確礙碎碑碗碟碧碰碳碼磁磨磷磺礙示禮社祖祝神祥票祭禁禍福禪離禽禾秀私秋種科秒秘租秤秦秩積稱移稀程稅稚穩稿稻稼稽穆穌積穎穗穩穫穴究窮空穿突窗窩窪窯窺竄立豎站競竟章童端竹竿笑筆笛符笨第籠等筋筍答策篩箏籌簽簡算管箭箱篇築篩篤篡籃籌籍籠簽籬米類粉粒粗粘糧粹精糊糕糖糟糧系糾紀約紅納紐純紗綱納縱紛紙紋紡線練組紳細織終絆紹繹經綁絨結繞繪給絡絕絞統絲絳絹綁綏經綜綠維綿緊緋緒續綺綽繩維綿繃繆縮縱縷總績繁繃繒織繕繞繡繪繩繪繳繼缸缺罐網羅罰罷罩罪置署罵羅羊美羞群義羽翁翅翔翹翠翻翼耀老考者而耍耐耕耗耳聳恥耽耿聊聯聘聚聰聲職聽肅肆肉肌肋肖肚肝腸股肢肥肩肯育肺腎腫脹脅胃膽背胎胖胚勝胞胡脈脊臟臍腦膿腳脫臉脾臘腐腕腥腦腫腰腳腹騰腿膀膏膚膜膝膠膩膨膳膺膽臉膿臂臆臉臟臣自臭至致與興舉舊舌舍舒舞舟航般艦船艙良艱色艷藝艾節芋芍芒芙芝蘆芬芭芯花芳芹芽葦蒼蘇苑苔苗苛若苦苯英蘋果范茄茅莖茶草荒荔荷莉莊莎莓莖莫萊蓮獲瑩莽菇菊菌菜菠菩華菱菲萃萄萊萌萍萎萬落葉著葛葡董葦葫葬蔥葵葷蒂蒙蒜蒲蒸蒼蓄蓉蓋蓑蓮蓯蔭蔽蔓蔗蔚蔡蔣蔥蔬蔭蔽蕉蕊蘊蕾薄薪薩藉藍藏藝藤藥藩藻蘆蘇蘊蘋蘑蘭蘿虎虐慮虔處虛虜虞號虧蟲虹雖蝦蝕蟻螞蚊蚌蚓蠶蚜蚝蛋蛙蛛蛟蛤蠻蜂蝸蜘蛛蜜蠟蜢蜥蝕蝗蝶融螺蟹蟾贏蠅蟻蠍蠢血行術街衙衛衝衡衣補表袋袍袖襪襲裁裂裝裕裙補裝裡製複褐褒褲襖襟西要覆見觀規視覽覺角解觸言譽計訂認討讓訓議訊記講諱謳訝許訛論訟諷設訪訣證評詛識詐訴診詞詔譯試詩誠話誕詢該詳語誤說誦請諸諾讀誹課誰調諒談誼謀諜謊諧謁謂諺謎謝謠謗謙講謝證譚譜識譯議護譽讀變讓讚谷豆豈豎豐象豪貌貝貞負貢財責賢敗賬貨質販貪貧貶購貯貫貳賤貼貴貸貿費賀賊賈賄賃賂贓資賑賒賦賭贖賞賜賠賴贅賺賽贊贈贊贏赤赦赫走赴趙趕起趁超越趨足躍跌跑距跟跡路跳踏踐踩踢踩蹤躍身躬軀躲車軋軌軒轉輪軟轟輕載較輔輛輩輝輯輸輻轄輾輿轉轍轟辛辭辣辨辯農邊遼達遷過邁運還這進遠違連遲追退送適逃選遜遞途通逛逝速造逢連逮週進逸逼逾遁遂遇遍過遏道達違遙遜遞遠遣適遭遮遲遷選遺遼邁還邀邁邊邏那邦邪郵邱鄰郁郊郎鄭部郭都鄂鄉鄙配酒酷酸醉醒醜醫醬釀采釋裡重量野金針釘釜釣釧鈣鈍鈔鐘鈉鋼鑰欽鈞鉤鈕錢鉗鑽鉀鐵鉑鈴鉛鉚鉤銅鋁銍銘銜銷鎖鋤鍋鋒鋅銳錯錨錫錄錐錦錠鍵鋸錳錯錢錦錫錯鍋鍵鍾鍛鍍鎂鎮鏈銷鎖鎧鎮鎳鎢鎬鎮鏡鏽鐘鐮鐵鑄鑒鑒鑛長門閃閉問闖閏閑間悶閘鬧閨聞閩閥閣閱閹閻闡闊闌隊防陽陰陣階阻阿附際陸陳陋陌降限陝陛院除隕險陪陰陳陵陶陷陸陽隆隊隋階隔際障隱隨險隸隻雄雅集雇雕雖雙雜雞離難雨雪雲零雷雹霧需霄震霉霍霓霖霜霞露霸霹靂青靜非靠面革靴靶鞋鞍鞘鞠鞭韋韌韓音韻頁頂頃項順須頑顧頓頒頌預顱領頗頸頡頰頭頻顆題額顏願顛類顧顯風飄飆飛食飢飯飲飼飽飾餃餅養餌餐餓餘館饒首香馬馭馱馴馳驅駁驢駛駒駐駝駕驛驍罵驕驗驚骨骸體高髮鬆鬍鬥鬧鬱鬼魂魅魔魚魯鮮鯉鯨鱷鳥鳩雞鳴鴉鴨鴻鴿鵝鵑鵝鵠鵬鶴鷹鸚鹽鹿麥麵麻麼黃黎黑默點黨鼎鼓鼠鼻齊齒齡龍龜佔併傾劇啞桿禦範級緣緩縫螢誌豔迴遊鑑閾響薦錨",
    "万与专业丛东丝丢两严丧个丰临为丽举么义乌乐乔习乡书买乱争于亏云亚产亩亲亵亿仅从仑仓仪们价众优伙会伞伟传伤伦伪伫体余佛作佣佩来仑侧侦偶偷备家杰伞仓仪价亿优储允元充兆先光克免儿党兰关兴兹养内两册写军农冯冰况冻净凄准凉凌减凑凛几凤凯凭击函刘则刚创删别判利刮到制刷券刺刻剂劲动务勋胜劳势勤劝匀汇区医华协单卖卫却厂厅历厉压厌厕厢厦厨厩去县参双发变叙叠叶号司叹吁合吉吊同名后吏吐向吓吕吗君吟否吧含听启吴呐吸吹吻吼呀呆呈告员呜呢周味呵呼命和咎咏咨咪咬咯咱哀品哄哆哇哈哉员哥哦哨哩哪哭哮哲哺哼唁呗唆唇唉唐唔唤唧售唯唱唾啃商啊问启啡啥啦啪啬啤啥喂善喇喉喊喋喏喑喔喘喜喝喧丧乔单喵喷喻嗅呛吗呜嗜嗟嗡嗣嗤嗷叹嘉尝嘛哗嘀器噪噫噬喷吨咛吓严啰囊四回因团园困围固国图圆圈土圣在圩圭地场圻址均坎坐坑块坚坛坜坝坞坟坠增墨墩壁垦压垒坏垄士壮声壳壶寿处备复夏夕外多夜够梦大天太夫央失头夷夸夹夺奖奥女奴奶奸好如妃妄妆妇妈妥妨妮妹妻姆姊始姐姑姓委姿威娃娅娘娱娄婆婚妇媒媛嫁嫂嫌嫩子孔孕字存孙学孪宁它宅宇守安宋完宏宗官宙定宛宜宝实客宣室宫宪害宴宵家容宽宾宿寂寄密富寒寓寝察寡实宁审写宽宝宠寸对寺寻导寿将专尊小少尔尖尘尚尝尤就尸尹尺尼尽尾尿局屁层居届屈屋展属山岁岂岗岚岛岭岳岸峡峰岛峻崇崎崖崩岚嵌岭屿岳川州巡工左巧巨巫差己已巴巷币帅师希帐帕帖帘带帧席帮常幅幕币帮干平年并幸干幻幼幽广庄庆庇床序库应底店庙庚府庞废度座库庭康庸廉廊廓廖厂厨厮庙厂废广厅延廷建开异弃弄弊式引弗弘弛弟张弥弦弧弯弱弹强归当录汇形彤彦彩彬彭彰影役彼往征径待律后徐徒得徘徊从御复循微德征彻心必忌忍志忘忙忠快念忽忿态怎怒怕怖思怠急怨总怼恒恢耻恨恩恭息恰恳恶恼悄悉悔悟悠患悦您悬悲闷情惊惑惜惠恶惰恼想惹愁愈愉意愚爱感愧慎慈态慌慎慕惨慢惯慧慨虑慰庆慷忧惫怜凭宪忆应懂恳懈应懦惩懒怀悬惧恋戈戏成我戒或战截戮戏戴户房所扁扇手才扎扑扒打扔托扛扣扦执扩扫扬扭扮扯扰扳扶批扼找承技抄把抑抒抓投抖抗折抚抛抢护报披抬抱抵抹押抽拂担拆拇拉拌拍拎拐拒拓拔拖拘拙招拜拟拢拣拥拦拧拨择括拭拮拯拱拳拴拷拼拽拾拿持挂指按挎挑挖挚挛挪振挺挽挟捆捉捋捍捎捏捐捕捞损捡换捣捧据捶捷捺捻掀掂扫抡推掩措掰掬拣揉揍描提插揖扬换握揣揩揪揭挥援损搏摇捣搜搞搬搭抢携摄摆摇摊摔摘摞摧摩摸摹撑撒撕撞撤撩抚撬播撮撰扑揿挞撼擂擅操擎擒担据挤擦拟搁掷扩摆攀拢拦攘搀携摄攒摊搅揽支收改攻放政故效敌敏救教敛敞敢散敦敬数敲整敌敷数敛毙文斋斑斗料斜斤斥断斯新方于施旁旅旋族旗无既日旦旧旨早旬旭旱时旺昂昆昌明昏易昔星映春昨昭是显晃晋晒晓晕晚昼晨普景晰晴晶智暂暑暖暗畅暂暮暴历昙晓暧旷曲更书曹曼曾替最会月有朋服朗望朝期木未末本术朱朴机杀杂权条来杨杰极构析林果枝枢枪枫架柏某染柔柜查柬柯柱柳柴标栋栏树栖样校核根格栽桂桃框案桌桐桑档桥桦桨桩梦梨梭梯械梳检棉棋棍棒棕枣棘棚栋棠森栖棵棺椅植椎椒椰杨枫业楚楷极概榜榨荣构枪乐楼标枢样朴树桦桥机椭横樱栏权次欢欣欧欲欺款钦歇歌歉欧欢止正此步武歧岁历归死歼残段杀壳毁母每毒比毕毛毫氏民气氢氧氨氮氯水永求汇汉汗污江池汤汪汰决汽沃沈沉没冲沙沟没泽沥沧沪沫沮河沸油治沼沾沿况泉泊泌法泛泡波泣泥注泪泰泳泻泼泽洁洋洒洗洛洞津洪洲活洽派流浅浆浇浊测济浏浑浓浙浚浦浩浪浮浴海浸涂消涉涌涎涕涛涝涟涡涣涤润涧涨涩淀渊渐渔渗温游湾湿溃溅滚滞满滤滥滨滩滴漂漆漏演漠汉涟漫渍涨渐浆泼洁潘潜润潮溃澄浇澈澎澜澡泽淀澳激浓浊湿济涛滥滨溅滤泻沈浏瀑濒泸潇濑沥潇湾火灭灯灰灵灾灿炉炎炒炕炙炫炮炭点炼炽烁烂烈无焦焰然煌煎烟煞煤照煮烦熄熊熏熔熙熟热燃灯炖烧烫焖营灿烛烩爆烁炉烂爪爬争爵父爷爽尔墙片版牌牙牛牡牢牧物牲牵特牺犯状犹狂独狭狮狱猎兽献玄率玉王玛玩环现玲玻珊珍珠班现球理琉琐琢琳琴琵琶琼瑛瑞瑟瑰瑶莹玛璃环玺琼瓜瓦瓶瓷甄甘甚甜生产用田由甲申电男甸画畅界畏畔留畜略毕异画番畴叠疏疑疗疫疯疡痪瘟瘤瘦疮瘫瘾发白百的皆皇皮皱皿盆盈益监盒盔盖盗盘盛盟目盲直相盼盾省眉看真眠眼众睁着睛睡督睦瞄睬睹瞎瞒瞪瞬了瞳瞻睑础知矩短矮矫石矿码砂砌砍研砖砚破砸础硕硬确碍碎碑碗碟碧碰碳码磁磨磷磺碍示礼社祖祝神祥票祭禁祸福禅离禽禾秀私秋种科秒秘租秤秦秩积称移稀程税稚稳稿稻稼稽穆稣积颖穗稳获穴究穷空穿突窗窝洼窑窥窜立竖站竞竟章童端竹竿笑笔笛符笨第笼等筋笋答策筛筝筹签简算管箭箱篇筑筛笃篡篮筹籍笼签篱米类粉粒粗粘粮粹精糊糕糖糟粮系纠纪约红纳纽纯纱纲纳纵纷纸纹纺线练组绅细织终绊绍绎经绑绒结绕绘给络绝绞统丝绛绢绑绥经综绿维绵紧绯绪续绮绰绳维绵绷缪缩纵缕总绩繁绷缯织缮绕绣绘绳绘缴继缸缺罐网罗罚罢罩罪置署骂罗羊美羞群义羽翁翅翔翘翠翻翼耀老考者而耍耐耕耗耳耸耻耽耿聊联聘聚聪声职听肃肆肉肌肋肖肚肝肠股肢肥肩肯育肺肾肿胀胁胃胆背胎胖胚胜胞胡脉脊脏脐脑脓脚脱脸脾腊腐腕腥脑肿腰脚腹腾腿膀膏肤膜膝胶腻膨膳膺胆脸脓臂臆脸脏臣自臭至致与兴举旧舌舍舒舞舟航般舰船舱良艰色艳艺艾节芋芍芒芙芝芦芬芭芯花芳芹芽苇苍苏苑苔苗苛若苦苯英苹果范茄茅茎茶草荒荔荷莉庄莎莓茎莫莱莲获莹莽菇菊菌菜菠菩华菱菲萃萄莱萌萍萎万落叶著葛葡董苇葫葬葱葵荤蒂蒙蒜蒲蒸苍蓄蓉盖蓑莲苁荫蔽蔓蔗蔚蔡蒋葱蔬荫蔽蕉蕊蕴蕾薄薪萨藉蓝藏艺藤药藩藻芦苏蕴苹蘑兰萝虎虐虑虔处虚虏虞号亏虫虹虽虾蚀蚁蚂蚊蚌蚓蚕蚜蚝蛋蛙蛛蛟蛤蛮蜂蜗蜘蛛蜜蜡蜢蜥蚀蝗蝶融螺蟹蟾赢蝇蚁蝎蠢血行术街衙卫冲衡衣补表袋袍袖袜袭裁裂装裕裙补装里制复褐褒裤袄襟西要覆见观规视览觉角解触言誉计订认讨让训议讯记讲讳讴讶许讹论讼讽设访诀证评诅识诈诉诊词诏译试诗诚话诞询该详语误说诵请诸诺读诽课谁调谅谈谊谋谍谎谐谒谓谚谜谢谣谤谦讲谢证谭谱识译议护誉读变让赞谷豆岂竖丰象豪貌贝贞负贡财责贤败账货质贩贪贫贬购贮贯贰贱贴贵贷贸费贺贼贾贿賃赂赃资赈赊赋赌赎赏赐赔赖赘赚赛赞赠赞赢赤赦赫走赴赵赶起趁超越趋足跃跌跑距跟迹路跳踏践踩踢踩踪跃身躬躯躲车轧轨轩转轮软轰轻载较辅辆辈辉辑输辐辖辗舆转辙轰辛辞辣辨辩农边辽达迁过迈运还这进远违连迟追退送适逃选逊递途通逛逝速造逢连逮周进逸逼逾遁遂遇遍过遏道达违遥逊递远遣适遭遮迟迁选遗辽迈还邀迈边逻那邦邪邮邱邻郁郊郎郑部郭都鄂乡鄙配酒酷酸醉醒丑医酱酿采释里重量野金针钉釜钓钏钙钝钞钟钠钢钥钦钧钩钮钱钳钻钾铁铂铃铅铆钩铜铝铚铭衔销锁锄锅锋锌锐错锚锡录锥锦锭键锯锰错钱锦锡错锅键钟锻镀镁镇链销锁铠镇镍钨镐镇镜锈钟镰铁铸鉴鉴矿长门闪闭问闯闰闲间闷闸闹闺闻闽阀阁阅阉阎阐阔阑队防阳阴阵阶阻阿附际陆陈陋陌降限陕陛院除陨险陪阴陈陵陶陷陆阳隆队隋阶隔际障隐随险隶只雄雅集雇雕虽双杂鸡离难雨雪云零雷雹雾需霄震霉霍霓霖霜霞露霸霹雳青静非靠面革靴靶鞋鞍鞘鞠鞭韦韧韩音韵页顶顷项顺须顽顾顿颁颂预颅领颇颈颉颊头频颗题额颜愿颠类顾显风飘飙飞食饥饭饮饲饱饰饺饼养饵餐饿余馆饶首香马驭驮驯驰驱驳驴驶驹驻驼驾驿骁骂骄验惊骨骸体高发松胡斗闹郁鬼魂魅魔鱼鲁鲜鲤鲸鳄鸟鸠鸡鸣鸦鸭鸿鸽鹅鹃鹅鹄鹏鹤鹰鹦盐鹿麦面麻么黄黎黑默点党鼎鼓鼠鼻齐齿龄龙龟占并倾剧哑杆御范级缘缓缝荧志艳回游鉴阈响荐锚",
)

# Offline per-character pinyin map (covers all characters in zh-CN/zh-TW labels & sections)
_PINYIN_GROUPS: Dict[str, str] = {
    "ai": "碍", "an": "暗案岸", "ao": "凹",
    "bai": "白", "ban": "版斑伴半板", "bang": "绑", "bao": "包保饱薄", "bei": "倍背被备",
    "ben": "本", "beng": "崩泵", "bi": "比蔽", "bian": "边变辨遍", "biao": "标表", "bie": "别",
    "bing": "并兵柄", "bo": "波播", "bu": "不布步部补",
    "cai": "材采彩裁菜", "can": "残参", "cang": "藏", "cao": "草操槽糙", "ce": "测", "ceng": "层",
    "cha": "叉插差", "chang": "长常场", "chao": "超", "che": "澈", "cheng": "程城成",
    "chi": "尺齿迟池", "chong": "冲", "chu": "出处初除触", "chuan": "传", "chuang": "窗",
    "chui": "垂", "chuo": "戳", "ci": "次", "cu": "粗", "cun": "存寸", "cuo": "错",
    "da": "大", "dai": "带待", "dan": "单淡", "dang": "挡档", "dao": "导道", "deng": "等",
    "di": "低底地", "dian": "点", "diao": "雕", "die": "叠", "ding": "定顶", "dong": "动",
    "dou": "抖斗", "du": "度独渡", "duan": "端断段", "dui": "对队", "dun": "顿",
    "e": "额", "er": "尔",
    "fa": "发法", "fan": "反范泛", "fang": "方防放", "fei": "非菲", "fen": "分", "feng": "峰缝",
    "fu": "服符浮负辅覆附复幅",
    "gai": "盖", "gan": "感杆", "gao": "高告", "ge": "各格骼", "gong": "工公", "gou": "构",
    "gu": "骨", "gua": "挂", "guai": "拐", "guan": "关管", "guang": "光", "gui": "归",
    "gun": "滚", "guo": "过果",
    "han": "含", "hao": "耗号", "he": "和合盒核", "heng": "衡", "hou": "后厚",
    "hu": "护呼糊户", "hua": "化滑画花", "huan": "换缓环", "hui": "回汇绘挥", "hun": "混",
    "huo": "活获",
    "ji": "基及即极级集击激积技寂机继计记辑", "jia": "加夹佳伽",
    "jian": "简剪减渐间建鉴箭件见荐检键", "jiang": "降将", "jiao": "焦交角较脚",
    "jie": "阶接界节截解街捷", "jin": "仅近进禁金", "jing": "精径静境景镜",
    "jiu": "救", "ju": "具据巨剧距聚锯举矩局", "jun": "均",
    "ka": "卡", "kai": "开", "kang": "抗", "ke": "可", "kong": "空控", "kou": "口",
    "kuai": "快块", "kuan": "宽", "kuang": "框", "kui": "溃", "kuo": "扩廓",
    "lang": "浪", "le": "乐", "lei": "累", "li": "离理力利立例历粒", "lian": "连联涟链",
    "liang": "亮量", "liao": "料", "lie": "列", "lin": "林", "liu": "留流", "lou": "楼",
    "lu": "录路滤", "lun": "轮", "luo": "逻", "lv": "率绿",
    "ma": "马玛码", "mai": "霾", "man": "漫", "mei": "每枚", "men": "门", "meng": "蒙孟",
    "mi": "密弥米", "mian": "面眠", "miao": "描", "ming": "明命名", "mo": "模默", "mu": "目木幕",
    "nei": "内", "neng": "能", "ni": "尼拟逆", "nie": "涅", "niu": "纽", "nong": "浓", "nuan": "暖",
    "ou": "耦",
    "pai": "排", "pan": "判盘", "pei": "配", "pi": "皮匹", "pian": "偏片", "pin": "品频",
    "ping": "平屏", "po": "破", "pu": "曝",
    "qi": "起启器其气期", "qian": "前浅钳", "qiang": "强墙", "qie": "切", "qin": "亲",
    "qing": "清晴轻倾擎", "qiong": "穹", "qiu": "球", "qu": "区取曲去", "quan": "全权圈",
    "que": "确缺", "qun": "群",
    "ran": "然染", "rao": "绕", "re": "热", "ren": "人认", "ri": "日", "rong": "冗容",
    "rou": "柔", "ru": "入", "ruan": "软", "rui": "瑞锐",
    "san": "散三", "sao": "扫", "se": "色", "sen": "森", "shan": "闪", "shang": "上赏",
    "she": "设射", "shen": "深", "sheng": "生升声",
    "shi": "时实史始示视试识事室势适世使式氏湿矢", "shou": "手首受收",
    "shu": "数书树属鼠竖枢输", "shua": "刷", "shuai": "衰", "shuang": "双", "shui": "水",
    "shun": "瞬", "shuo": "烁", "su": "素速", "suan": "算", "sui": "随", "suo": "所锁索缩",
    "ta": "他塔", "tai": "台抬态太汰", "tan": "滩弹", "tao": "套淘", "te": "特",
    "ti": "体提梯蹄替剔题", "tian": "天", "tiao": "调跳条", "tie": "贴", "ting": "停亭",
    "tong": "通同统", "tou": "头透投", "tu": "图凸", "tui": "退推",
    "wai": "外", "wan": "完", "wang": "网", "wei": "为未位尾围微", "wen": "文纹",
    "wu": "无武物雾舞",
    "xi": "吸西系细晰息戏析隙", "xia": "下", "xian": "先显现限线弦鲜陷",
    "xiang": "相向响像项箱详象", "xiao": "小效消", "xie": "写斜协", "xin": "新心",
    "xing": "行型形性", "xiu": "休修", "xu": "虚序续绪", "xuan": "选旋眩渲",
    "xue": "学", "xun": "讯循",
    "ya": "压哑亚", "yan": "延艳掩言", "yang": "样阳", "yao": "遥",
    "yi": "一移义异译溢漪亿抑忆已益", "yin": "引阴隐音", "ying": "应硬映影营荧",
    "yong": "用", "you": "优由游右有", "yu": "与余于语羽御域阈预", "yuan": "原元源远缘圆援",
    "yue": "越", "yun": "云运",
    "za": "杂", "zai": "载", "zao": "早", "ze": "泽", "zeng": "增", "zha": "闸",
    "zhan": "展战占", "zhang": "障", "zhao": "照着罩", "zhe": "者遮折", "zhen": "帧阵诊",
    "zheng": "整", "zhi": "之只直指知止值制质置志致智滞植至执", "zhong": "中重终",
    "zhou": "周", "zhu": "主柱注逐筑著伫助", "zhuan": "转", "zhuang": "装状", "zhui": "锥追",
    "zhun": "准", "zhuo": "桌浊", "zi": "自子字姿资", "zong": "总", "zu": "组阻",
    "zui": "最", "zun": "遵", "zuo": "坐作",
}
_CHAR_PINYIN: Dict[str, str] = {
    ch: py for py, chs in _PINYIN_GROUPS.items() for ch in chs
}

# Longest-first polyphone replacements applied to the simplified string when building syllables
_SYLLABLE_OVERRIDES: List[Tuple[str, List[str]]] = [
    ("重载", ["chong", "zai"]), ("重新", ["chong", "xin"]), ("重启", ["chong", "qi"]),
    ("重复", ["chong", "fu"]), ("重叠", ["chong", "die"]),
    ("调试", ["tiao", "shi"]), ("调整", ["tiao", "zheng"]), ("调节", ["tiao", "jie"]),
    ("调度", ["tiao", "du"]), ("色调", ["se", "diao"]), ("单调", ["dan", "diao"]),
    ("弹窗", ["tan", "chuang"]), ("弹出", ["tan", "chu"]), ("弹性", ["tan", "xing"]),
    ("反弹", ["fan", "tan"]), ("行数", ["hang", "shu"]), ("行列", ["hang", "lie"]),
    ("着色", ["zhuo", "se"]), ("较量", ["jiao", "liang"]), ("参差", ["cen", "ci"]),
    ("隐藏", ["yin", "cang"]), ("长", ["chang"]), ("差", ["cha"]),
]

# Common full-pinyin word & cross-script (zh-TW <-> zh-CN) search aliases
_WORD_PINYIN: List[Tuple[str, str]] = [
    ("阴影", "yinying"), ("光影", "guangying"), ("光照", "guangzhao"),
    ("雾效", "wuxiao"), ("大气", "daqi"), ("水面", "shuimian"), ("水体", "shuiti"),
    ("折射", "zheshe"), ("反射", "fanshe"), ("帧率", "zhenlv"), ("帧数", "zhenshu"),
    ("影格率", "zhenlv"), ("影格数", "zhenshu"), ("插值", "chazhi"),
    ("视距", "shiju"), ("人数", "renshu"), ("同屏", "tongping"), ("材质", "caizhi"),
    ("纹理", "wenli"), ("高清", "gaoqing"), ("法线", "faxian"),
    ("抗锯齿", "kangjuchi"), ("反锯齿", "kangjuchi"), ("超分", "chaofen"),
    ("后处理", "houchuli"), ("色调", "sediao"), ("泛光", "fanguang"),
    ("景深", "jingshen"), ("分辨率", "fenbianlv"), ("解析度", "fenbianlv"),
    ("无边框", "wubiankuang"), ("全屏", "quanping"), ("窗口", "chuangkou"),
    ("输入法", "shurufa"), ("热键", "rejian"), ("快捷键", "kuaijiejian"),
    ("手柄", "shoubing"), ("控制器", "shoubing"), ("菜单", "caidan"), ("选单", "caidan"),
    ("主题", "zhuti"), ("界面", "jiemian"), ("语言", "yuyan"), ("缩放", "suofang"),
    ("透明", "touming"), ("性能", "xingneng"), ("效能", "xingneng"),
    ("音频", "yinpin"), ("音讯", "yinpin"), ("音效", "yinxiao"),
    ("语音", "yuyin"), ("混音", "hunyin"), ("混响", "hunxiang"),
    ("播片", "bopian"), ("视频", "shipin"), ("影片", "shipin"),
    ("快载", "kuaizai"), ("加载", "jiazai"), ("移植", "yizhi"),
    ("孟获", "menghuo"), ("关卡", "guanka"), ("地图", "ditu"), ("剧本", "juben"),
    ("无双", "wushuang"), ("招式", "zhaoshi"), ("武器", "wuqi"), ("鉴赏", "jianshang"),
    ("截图", "jietu"), ("存档", "cundang"), ("预设", "yushe"), ("默认", "moren"),
    ("开启", "kaiqi"), ("启用", "qiyong"), ("开关", "kaiguan"), ("强度", "qiangdu"),
    ("距离", "juli"), ("质量", "zhiliang"), ("精度", "jingdu"), ("偏移", "pianyi"),
    ("显存", "xiancun"), ("线程", "xiancheng"), ("缓存", "huancun"), ("快取", "huancun"),
    ("日志", "rizhi"), ("热重载", "rechongzai"), ("重载", "chongzai"), ("重启", "chongqi"),
    ("调试", "tiaoshi"), ("除错", "tiaoshi"), ("进阶", "gaoji"), ("高级", "gaoji"),
    ("垂直同步", "chuizhitongbu"), ("环境光", "huanjingguang"), ("软粒子", "ruanlizi"),
    ("锐化", "ruihua"), ("草地", "caodi"), ("树木", "shumu"), ("地形", "dixing"),
    ("骨骼", "guge"), ("布料", "buliao"), ("相机", "xiangji"),
    ("屏幕", "pingmu"), ("荧幕", "pingmu"), ("萤幕", "pingmu"),
    ("弹窗", "tanchuang"), ("采样", "caiyang"), ("取样", "caiyang"),
    ("着色器", "zhuoseqi"), ("配色", "peise"), ("锚点", "maodian"),
]


def chinese_char_initial(ch: str) -> str:
    sc = ch.translate(_T2S_MAP)
    if sc in _CHAR_PINYIN:
        return _CHAR_PINYIN[sc][0]
    try:
        b = sc.encode("gb2312")
    except UnicodeEncodeError:
        return ""
    if len(b) != 2:
        return ""
    code = (b[0] << 8) | b[1]
    if code < 0xB0A1 or code > 0xD7F9:
        return ""
    res = "a"
    for bound, letter in _GB2312_BOUNDS:
        if code >= bound:
            res = letter
        else:
            break
    return res


def _text_to_pinyin_tokens(sc: str) -> Tuple[str, str]:
    """Convert simplified Chinese + ASCII text into (initials, full_pinyin)."""
    init_chars: List[str] = []
    full_chars: List[str] = []
    i = 0
    n = len(sc)
    while i < n:
        matched = False
        for phrase, syls in _SYLLABLE_OVERRIDES:
            plen = len(phrase)
            if plen > 1 and sc.startswith(phrase, i):
                for s in syls:
                    init_chars.append(s[0])
                    full_chars.append(s)
                i += plen
                matched = True
                break
        if matched:
            continue
        ch = sc[i]
        if "a" <= ch.lower() <= "z" or "0" <= ch <= "9":
            lo = ch.lower()
            init_chars.append(lo)
            full_chars.append(lo)
        else:
            ov = None
            for phrase, syls in _SYLLABLE_OVERRIDES:
                if len(phrase) == 1 and ch == phrase:
                    ov = syls[0]
                    break
            if ov:
                init_chars.append(ov[0])
                full_chars.append(ov)
            elif ch in _CHAR_PINYIN:
                py = _CHAR_PINYIN[ch]
                init_chars.append(py[0])
                full_chars.append(py)
            else:
                ini = chinese_char_initial(ch)
                if ini:
                    init_chars.append(ini)
        i += 1
    return "".join(init_chars), "".join(full_chars)


def make_search_index(text: str) -> str:
    """Generate ASCII pinyin initials, full pinyin, and cross-script alias tokens."""
    sc = text.translate(_T2S_MAP)
    tokens: List[str] = []
    try:
        from pypinyin import lazy_pinyin, Style  # type: ignore

        initials = re.sub(r"[^a-z0-9]", "", "".join(lazy_pinyin(sc, style=Style.FIRST_LETTER, errors="ignore")).lower())
        full = re.sub(r"[^a-z0-9]", "", "".join(lazy_pinyin(sc, style=Style.NORMAL, errors="ignore")).lower())
        if initials:
            tokens.append(initials)
        if full and full not in tokens:
            tokens.append(full)
    except Exception:
        initials, full = _text_to_pinyin_tokens(sc)
        if initials:
            tokens.append(initials)
        if full and full not in tokens:
            tokens.append(full)

    for w, py in _WORD_PINYIN:
        if w in sc and py not in tokens:
            if not any(py in t for t in tokens):
                tokens.append(py)
    return " ".join(tokens)


def parse_ini_sections(path: Path) -> Dict[str, OrderedDict[str, str]]:
    data: Dict[str, OrderedDict[str, str]] = {}
    cur_sec = ""
    raw = path.read_text(encoding="utf-8-sig")
    for line in raw.splitlines():
        s = line.strip()
        if not s or s.startswith(";") or s.startswith("#"):
            continue
        if s.startswith("[") and "]" in s:
            cur_sec = s[1 : s.index("]")].strip()
            data.setdefault(cur_sec, OrderedDict())
            continue
        if "=" in s and cur_sec:
            k, v = s.split("=", 1)
            data[cur_sec][k.strip()] = v.strip()
    return data


def build_english_pack_text(
    params: List[ParamInfo], ui_keys: OrderedDict[str, str], stages: List[str], is_template: bool
) -> str:
    lines: List[str] = []
    header = "Template" if is_template else "English (US)"
    lines.append(f"; _sm5mod Language Pack - {header} (UTF-8)")
    lines.append("; Auto-generated/verified by tools/gen_lang_template.py")
    lines.append("")
    lines.append("[Meta]")
    lines.append("Name=English" if not is_template else "Name=Template (en-US)")
    lines.append("FontPrimary=Segoe UI")
    lines.append("FontFallback1=Microsoft YaHei UI")
    lines.append("FontFallback2=Yu Gothic UI")
    lines.append("")
    lines.append("[UI]")
    for k, v in ui_keys.items():
        lines.append(f"{k}={v}")
    lines.append("")
    lines.append("[Section]")
    seen_secs: List[str] = []
    for p in params:
        if p.section not in seen_secs:
            seen_secs.append(p.section)
            lines.append(f"{p.section}={p.section}")
    lines.append("")
    lines.append("[Stage]")
    for idx, name in enumerate(stages):
        lines.append(f"Stage{idx:02d}={name}")
    lines.append("")
    lines.append("[Param]")
    cur_sec = None
    for p in params:
        if p.section != cur_sec:
            cur_sec = p.section
            lines.append(f"; --- {cur_sec} ---")
        lines.append(f"{p.section}.{p.key}.label={p.label}")
        if p.tooltip:
            lines.append(f"{p.section}.{p.key}.tip={p.tooltip}")
        for ei, en in enumerate(p.enum_names):
            lines.append(f"{p.section}.{p.key}.enum.{ei}={en}")
    lines.append("")
    if is_template:
        lines.append("[SearchIndex]")
        lines.append("; Optional ASCII phonetic / pinyin search tokens per Section.Key")
        lines.append("")
    return "\n".join(lines)


def update_pinyin_index(ini_path: Path, params: List[ParamInfo]) -> int:
    raw = ini_path.read_text(encoding="utf-8-sig")
    parsed = parse_ini_sections(ini_path)
    p_sec = parsed.get("Param", OrderedDict())
    s_sec = parsed.get("Section", OrderedDict())

    # Strip existing [SearchIndex] section if present
    out_lines: List[str] = []
    skip = False
    for line in raw.splitlines():
        st = line.strip()
        if st.startswith("[") and "]" in st:
            sec_name = st[1 : st.index("]")].strip()
            if sec_name.lower() == "searchindex":
                skip = True
                continue
            else:
                skip = False
        if not skip:
            out_lines.append(line)

    while out_lines and out_lines[-1].strip() == "":
        out_lines.pop()

    out_lines.append("")
    out_lines.append("[SearchIndex]")
    count = 0
    for p in params:
        lbl = p_sec.get(f"{p.section}.{p.key}.label", p.label)
        sec_lbl = s_sec.get(p.section, p.section)
        tok_lbl = make_search_index(lbl)
        tok_sec = make_search_index(sec_lbl)
        combined = []
        for t in (tok_lbl + " " + tok_sec).split():
            if t not in combined:
                combined.append(t)
        if combined:
            out_lines.append(f"{p.section}.{p.key}={' '.join(combined)}")
            count += 1
    out_lines.append("")

    ini_path.write_text("\n".join(out_lines), encoding="utf-8")
    return count


def check_pack(
    ini_path: Path, params: List[ParamInfo], ui_keys: OrderedDict[str, str], stages: List[str]
) -> Tuple[int, int]:
    parsed = parse_ini_sections(ini_path)
    missing = 0
    obsolete = 0

    expected_ui = set(ui_keys.keys())
    actual_ui = set(parsed.get("UI", {}).keys())
    miss_ui = sorted(expected_ui - actual_ui)
    obs_ui = sorted(actual_ui - expected_ui)

    expected_sec = {p.section for p in params}
    actual_sec = set(parsed.get("Section", {}).keys())
    miss_sec = sorted(expected_sec - actual_sec)
    obs_sec = sorted(actual_sec - expected_sec)

    expected_stage = {f"Stage{i:02d}" for i in range(len(stages))}
    actual_stage = set(parsed.get("Stage", {}).keys())
    miss_stage = sorted(expected_stage - actual_stage)

    expected_param = set()
    for p in params:
        expected_param.add(f"{p.section}.{p.key}.label")
        if p.tooltip:
            expected_param.add(f"{p.section}.{p.key}.tip")
        for ei in range(len(p.enum_names)):
            expected_param.add(f"{p.section}.{p.key}.enum.{ei}")
    actual_param = set(parsed.get("Param", {}).keys())
    miss_param = sorted(expected_param - actual_param)
    obs_param = sorted(actual_param - expected_param)

    missing = len(miss_ui) + len(miss_sec) + len(miss_stage) + len(miss_param)
    obsolete = len(obs_ui) + len(obs_sec) + len(obs_param)

    print(f"=== Check {ini_path.name} ===")
    print(f"  [UI]      missing={len(miss_ui)}, obsolete={len(obs_ui)}")
    print(f"  [Section] missing={len(miss_sec)}, obsolete={len(obs_sec)}")
    print(f"  [Stage]   missing={len(miss_stage)}")
    print(f"  [Param]   missing={len(miss_param)}, obsolete={len(obs_param)}")
    print(f"  [SearchIndex] entries={len(parsed.get('SearchIndex', {}))}")
    for tag, lst in [
        ("miss UI", miss_ui),
        ("obs UI", obs_ui),
        ("miss Section", miss_sec),
        ("miss Stage", miss_stage),
        ("miss Param (first 10)", miss_param[:10]),
        ("obs Param (first 10)", obs_param[:10]),
    ]:
        if lst:
            print(f"    {tag}: {', '.join(lst)}")
    return missing, obsolete


def main() -> int:
    ap = argparse.ArgumentParser(description="_sm5mod i18n template & validator")
    ap.add_argument("--summary", action="store_true", help="Print extracted counts")
    ap.add_argument("--gen-template", action="store_true", help="Write config/lang/template.ini")
    ap.add_argument("--gen-en", action="store_true", help="Write config/lang/en-US.ini")
    ap.add_argument("--gen-pinyin", nargs="+", metavar="INI", help="Generate [SearchIndex] for Chinese INI(s)")
    ap.add_argument("--check", nargs="*", metavar="INI", help="Validate language pack(s)")
    args = ap.parse_args()

    params = extract_all_params()
    ui_keys = extract_all_ui_keys()
    stages = extract_stage_names()
    secs = OrderedDict((p.section, True) for p in params)

    if args.summary or (
        not args.gen_template and not args.gen_en and not args.gen_pinyin and args.check is None
    ):
        print(f"Extracted: {len(params)} params, {len(secs)} sections, {len(ui_keys)} UI keys, {len(stages)} stages")
        print("Sections:", ", ".join(secs.keys()))

    if args.gen_template:
        LANG_DIR.mkdir(parents=True, exist_ok=True)
        out = LANG_DIR / "template.ini"
        out.write_text(build_english_pack_text(params, ui_keys, stages, True), encoding="utf-8")
        print(f"Wrote {out} ({len(params)} params, {len(ui_keys)} UI keys)")

    if args.gen_en:
        LANG_DIR.mkdir(parents=True, exist_ok=True)
        out = LANG_DIR / "en-US.ini"
        out.write_text(build_english_pack_text(params, ui_keys, stages, False), encoding="utf-8")
        print(f"Wrote {out} ({len(params)} params, {len(ui_keys)} UI keys)")

    if args.gen_pinyin:
        for p in args.gen_pinyin:
            fp = Path(p)
            if not fp.is_absolute():
                fp = ROOT / fp
            n = update_pinyin_index(fp, params)
            print(f"Updated [SearchIndex] in {fp} ({n} entries)")

    if args.check is not None:
        targets = [Path(p) if Path(p).is_absolute() else ROOT / p for p in args.check]
        if not targets and LANG_DIR.exists():
            targets = sorted(p for p in LANG_DIR.glob("*.ini") if p.name.lower() != "template.ini")
        total_err = 0
        for t in targets:
            m, o = check_pack(t, params, ui_keys, stages)
            total_err += m + o
        return 1 if total_err > 0 else 0

    return 0


if __name__ == "__main__":
    sys.exit(main())
