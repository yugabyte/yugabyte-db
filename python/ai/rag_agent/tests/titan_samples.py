"""Text samples with the token counts Titan v1 reported for them (MEKO-1392).

Measured against amazon.titan-embed-text-v1 in us-east-1 on 2026-11-30, from
Titan's own inputTextTokenCount. Each sample is a short passage repeated to the
length in SAMPLES; the count is for that exact string.
"""

EN_PROSE = (
    "The committee met to review the proposal for the new regional transport "
    "plan. Members discussed how the changes would affect commuters who travel "
    "between the suburbs and the city centre every day, and whether the "
    "existing budget could absorb the cost of additional services during the "
    "evening hours. Several members asked for a clearer explanation of how "
    "the timetable would be published and how passengers would be informed. "
)

EN_MEETING = (
    "Action items 11/20/26: (1) J. Kowalski to confirm PO #4471-B by 11/24; "
    "(2) migrate db-prod-03 to r7g.2xlarge, ETA 12/02, owner: S. Patel; "
    "(3) p99 latency 412ms -> target <250ms; QPS 18,450 peak at 09:15 UTC. "
    "Ticket INFRA-2291, INFRA-2293; cost delta +$3,120/mo (est.). "
    "Vendor call w/ Acme (A. Nguyen, R. O'Brien) re: SLA 99.95% vs 99.9%. "
    "Q4 OKR KR2.3: 7/12 done; KR2.4 blocked on SSO (SAML 2.0, Okta tenant "
    "acme-prod.okta.com). Next sync Tue 10:30 PT / 19:30 CET. "
)

EN_TABLE_AS_PROSE = (
    "Row 1: Region is us-east-1, Instances is 42, CPU % is 63.5, Memory GiB "
    "is 1,344, Cost USD is 18,220.75. Row 2: Region is eu-west-2, Instances "
    "is 17, CPU % is 48.1, Memory GiB is 544, Cost USD is 7,930.10. Row 3: "
    "Region is ap-south-1, Instances is 9, CPU % is 71.9, Memory GiB is 288, "
    "Cost USD is 4,105.00. "
)

HU_LEGAL = (
    "A Kormány az Alaptörvény 15. cikk (3) bekezdésében meghatározott eredeti "
    "jogalkotói hatáskörében, figyelemmel a közúti közlekedésről szóló 1988. "
    "évi I. törvény 48. § (3) bekezdés b) pontjában kapott felhatalmazásra a "
    "következőket rendeli el. A nyilvántartásba vételi eljárás során a "
    "hatóság köteles az ügyfél kérelmét haladéktalanul megvizsgálni, és "
    "amennyiben a benyújtott okiratok hiányosak, a hiánypótlásra legfeljebb "
    "tizenöt napos határidőt tűz ki. A szomszédjogok gyakorlása során a "
    "tulajdonos köteles tartózkodni minden olyan magatartástól, amellyel "
    "másokat, különösen szomszédait szükségtelenül zavarná, vagy amellyel "
    "jogaik gyakorlását veszélyeztetné. A tisztességes eljáráshoz való jog "
    "magában foglalja a bírósághoz fordulás jogát, a fegyveregyenlőséget és "
    "az ésszerű határidőn belüli elbírálás követelményét. "
)

DE_PROSE = (
    "Die Verordnung über die Zulassung von Fahrzeugen zum Straßenverkehr "
    "regelt die Voraussetzungen, unter denen Kraftfahrzeuge und ihre Anhänger "
    "auf öffentlichen Straßen in Betrieb genommen werden dürfen. Die "
    "Zulassungsbehörde prüft die Übereinstimmungsbescheinigung und die "
    "Versicherungsbestätigung, bevor sie das Kennzeichen zuteilt. "
)

ZH_PROSE = (
    "委员会召开会议，审议新的区域交通规划方案。成员们讨论了这些变化将如何影响每天往返于郊区和市中心之间的通勤者，"
    "以及现有预算能否承担晚间增加服务的费用。几位成员要求更清楚地说明时刻表将如何公布，以及如何通知乘客。"
)

JA_PROSE = (
    "委員会は新しい地域交通計画の提案を検討するために会合を開いた。委員たちは、郊外と市の中心部の間を毎日移動する"
    "通勤者にこの変更がどのような影響を与えるか、また既存の予算で夜間の追加運行の費用を賄えるかどうかについて議論した。"
)

CSV_NUMERIC = "".join(
    f"{i},{1000 + i * 37 % 911},{(i * 7919) % 100000 / 100:.2f},2026-11-{i % 28 + 1:02d},"
    f"SKU-{i * 131 % 9973:05d}\n" for i in range(1, 400)
)

CODE = (
    "def resolve(path: str, base: Optional[str] = None) -> Path:\n"
    "    p = Path(path).expanduser()\n"
    "    if not p.is_absolute() and base:\n"
    "        p = Path(base) / p\n"
    "    return p.resolve(strict=False)\n\n"
)


def sample(text: str, chars: int) -> str:
    return (text * (chars // len(text) + 1))[:chars]


SAMPLES = {
    "en_prose": sample(EN_PROSE, 12000),
    "en_meeting_notes": sample(EN_MEETING, 12000),
    "en_table_as_prose": sample(EN_TABLE_AS_PROSE, 12000),
    "hu_legal": sample(HU_LEGAL, 12000),
    "de_prose": sample(DE_PROSE, 12000),
    "csv_numeric": sample(CSV_NUMERIC, 6000),
    "code_python": sample(CODE, 10000),
    "zh_prose": sample(ZH_PROSE, 4000),
    "ja_prose": sample(JA_PROSE, 4000),
}


TITAN_V1_TOKENS = {
    "en_prose": 2057,
    "en_meeting_notes": 6133,
    "en_table_as_prose": 5957,
    "hu_legal": 4516,
    "de_prose": 2422,
    "csv_numeric": 5670,
    "code_python": 3228,
    "zh_prose": 2346,
    "ja_prose": 2126,
}
