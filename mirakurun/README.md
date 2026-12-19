# Mirakurun用チューナーコマンド

`fz2-ts` は Mirakurun の tuners.yml `command` 形式で使うラッパー（POSIX sh）です。
CFW未投入ならRAMへ自動投入し、投入済みなら再利用して、選局後に
MULTI2暗号化のままのTSを標準出力へ流します。解放時はMirakurunのSIGTERMで
STREAMを停止します（CFWはRAMに残置）。

## 配置

以下の実行ファイル群を `/opt/bin/` に置く前提です（Docker版Mirakurunでは
ホスト側のマウント先に配置）。

- `fz2-ts`（本フォルダ）
- `fz2-tune`（`../tools/fz2_tune.c` をビルドしたもの）
- `fz2-ts_grab`、`fz2-frc1_load`（MB8AC031-CFW の sample をビルドしたもの）
- `frc1-fz2.frc`（MB8AC031-CFW を `../board/fz2.json` でビルドしたもの）

## tuners.yml 例

```yaml
- name: FZ2
  types:
    - GR
  command: /opt/bin/fz2-ts --channel <channel>
  decoder: arib-b25-stream-test
  isDisabled: false
```

`decoder` を付けるとB-CAS側で復号済みのTSが得られます。
付けなければMULTI2暗号化のまま出力されます。

## 実機確認

既存チューナーと並行して割り当て・取得・解放でき、EPG取得が両チューナーで
回ることを確認済みです。
