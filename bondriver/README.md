# BonDriver_FZ2

I-O DATA GV-MVP/FZ2（USB `04BB:0541`）向け BonDriver（IBonDriver / IBonDriver2、x64）。
RAM常駐カスタムファームウェア（CFW）を介して地上波物理ch 13〜62を選局し、
放送TSをそのまま（MULTI2暗号化のまま）出力します。復号は下流のB-CASデコーダ側で行ってください。

## 仕組み

- USB通信は WinUSB 経由です。
- Open時、CFWが応答（IDENTIFY）しなければ、DLLと同じフォルダの
  `frc1-fz2.frc`（FRC1コンテナ）を**RAMにのみ**投入します。
  不揮発領域は書き換えません。USBを抜けば純正ローダ状態に戻ります。
- Close（チューナー解放）時はSTREAMを停止し、CFWはRAMに残します。
  再Open時はIDENTIFY確認から始め、投入済みなら再投入しません。
- 選局はFE電源投入＋Sony SMT-MJ111初期化列＋周波数設定
  （473143 + 6000×(ch−13) kHz）で、ロック確認後にTS取得を開始します。
  実測値は `../board/fz2.json`（機種行）に記録しています。

## 必要なもの

1. **WinUSBドライバ**：Zadig等で `VID_04BB&PID_0541` に WinUSB を割り当ててください。
   純正ドライバは置き換わります（戻す場合はデバイスマネージャーからドライバを削除／更新）。
2. **CFWコンテナ `frc1-fz2.frc`**：MB8AC031-CFW を FZ2 機種行（`../board/fz2.json`）で
   ビルドしたもの。DLLと同じフォルダに置いてください
   （場所は `BonDriver_FZ2.ini` の `FrcPath` で変更可）。
   このリポジトリにはバイナリを含めていません。
3. **B-CASデコーダ**：出力はMULTI2暗号化のままです。TVTest等の
   デコーダ（B25）やカードリーダーを別途用意してください。FZ2自体にカードスロットはありません。

## ビルド

GitHub Actions（windows-latest、MSVC x64）でビルドし、DLLを artifact として配布します。
ローカルでは CMake でビルドできます（MinGWでも可）。

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
```

## チャンネル

- チューニング空間 0「Terrestrial」、チャンネル 0〜49 が物理ch 13〜62 に対応します。
- 旧式の `SetChannel(BYTE)` は 13〜62 を物理chとして扱い、それ以外は 13+値 とします。
- チャンネル名は「13ch (473MHz)」形式、チューナー名は「GV-MVP/FZ2 (CFW)」です。
- 信号レベル（`GetSignalLevel`）は復調ICのCNRカウンタ（レジスタ 0x8B〜0x8D）を
  CFW経由で読み、TC90522系の換算式でC/N（dB）に変換して返します。
  未選局・ロック外では 0 です。

## 注意

- 実機確認は CFW 投入・選局ロック・TS取得（Mirakurun経由）まで実施済みですが、
  本DLL自体のWindows実機動作は未確認です。
- 純正ドライバ／純正ファームウェア／キャプチャ等は含みません。自作ソースと機種行のみです。

## ライセンス

MIT（`LICENSE` 参照）。CFW本体は別プロジェクトのライセンスに従います。
