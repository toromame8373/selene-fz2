# selene-fz2

I-O DATA GV-MVP/FZ2（USB `04BB:0541`、MB86M03A + Sony SMT-MJ111）を、
RAM常駐カスタムファームウェア（CFW）経由で地上波チューナーとして使うための一式です。
放送TSはそのまま（MULTI2暗号化のまま）出力します。復号は下流のB-CASデコーダ側で行ってください。

CFWはRAM投入のみで、不揮発領域は書き換えません。USBを抜けば純正ローダ状態に戻ります。

## 構成

| フォルダ | 内容 |
|---|---|
| `bondriver/` | Windows用 BonDriver（IBonDriver / IBonDriver2、x64）。GitHub Actionsでビルド |
| `board/` | CFW機種行 `fz2.json`（実測値。MB8AC031-CFW の `config/devices/` に置く形） |
| `tools/` | 選局プログラム `fz2_tune.c`（C）、FRQ1クライアント `frq1_client.py` |
| `mirakurun/` | Mirakurun用チューナーコマンド `fz2-ts`（sh）と設定例 |
| `docs/` | 実測で確定した知見（hook、FE電源、aux-slot経路、TS入口値など） |

## 仕組み

- 土台のCFW本体は既存の [MB8AC031-CFW](https://github.com/soralis0912/MB8AC031-CFW)（MIT）です。
  本リポジトリの成果物は、FZ2向け機種行を実測で埋めたことと、ホスト側プログラム群です。
- Open時、CFWが応答しなければFRC1コンテナをRAMにのみ投入します。
  解放（Close）時はSTREAMを停止し、CFWはRAMに残します。再OpenはIDENTIFY確認から始めます。
- 選局はFE電源投入＋Sony SMT-MJ111初期化列＋周波数設定
  （473143 + 6000×(ch−13) kHz、物理ch 13〜62）で、ロック確認後にTS取得を開始します。

## 必要なもの

1. **CFWコンテナ `frc1-fz2.frc`**：MB8AC031-CFW を `board/fz2.json` でビルドしたもの。
   このリポジトリにはバイナリを含めていません。
2. **B-CASデコーダ**：出力はMULTI2暗号化のままです。FZ2自体にカードスロットはありません。
3. BonDriver使用時は Zadig 等で `VID_04BB&PID_0541` に WinUSB を割り当ててください
   （詳細は `bondriver/README.md`）。

## 実機確認状況

- CFW RAM投入、選局ロック、TS取得（scrambled多数、ccジャンプ0）を実機確認済み。
- MirakurunのGRチューナーとして登録し、既存チューナーと並行動作・解放・EPG取得を確認済み。
- BonDriver DLL自体のWindows実機動作は未確認です。

## 含めていないもの

純正ドライバ展開物、純正ファームウェア、USBキャプチャ、シリアル番号、TS、CFWバイナリは含みません。
自作ソースと機種行、知見ドキュメントのみです。

## ライセンス

MIT（`LICENSE` 参照）。CFW本体は別プロジェクトのライセンス（MIT）に従います。
