# tools

- `fz2_tune.c` — 選局プログラム（C）。CFW常駐状態でFE電源投入＋Sony SMT-MJ111
  初期化＋物理ch 13〜62選局・ロック確認を行う。
  終了コード: 0=ロック、1=選局/転送失敗、2=使い方、3=CFW非常駐
  （呼び出し側がRAM投入して再試行できる）。
  ビルドには MB8AC031-CFW 側の `chipio.h` / `frq1.h` が必要です
  （CFW本体は別プロジェクトのため同梱していません）。
- `frq1_client.py` — FRQ1枠でCFWと通信する補助クライアント（Python）。
