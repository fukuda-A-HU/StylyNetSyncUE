# UE 5.8 実機 E2E（本物の UE クライアント + 公式 STYLY サーバー + 公式 Python クライアント）

`Tests/Standalone/` は UE なしでコアを検証するが、こちらは **UE 5.8 のヘッドレスクライアント 2 台** を公式サーバー（`styly-netsync-server@0.17.5`）に
つなぎ、公式 Python クライアント（`styly_netsync.client`）を同じルームに入れて、プラグインの UE 層を端から端まで検証する。

## 実行

Windows（UE 5.8 と `uv` が入っていること。プロジェクトはビルド済みであること。UnrealEditor でこのプロジェクトを開いていないこと）:

```powershell
cd <プロジェクトのルート>
uv run --no-project --with styly-netsync-server==0.17.5 --with psutil python Tests\UE\run_ue_e2e.py
```

オプション: `--engine <UE のルート>`（既定 `C:\Program Files\Epic Games\UE_5.8`）、`--out <出力先>`（既定 `Saved\UEE2E\<日時>`、各 UE のログ・サーバーログ・`report.json`）、
`--ue-start-timeout <秒>`（既定 600）、`--skip-offline`。終了コードは全項目合格で 0。所要時間は約 2 分（初回の UE 起動はシェーダ・DDC 次第で長くなる）。

ポートは衝突しにくい値を使う: control 29555 / transform 29557 / pub 29556 / ディスカバリ(UDP) 29999 / REST 29800（使用中なら中止する）。
UE は `ServerAddress` を空のまま、ディスカバリポートだけを引数で受け取り、localhost の TCP プローブによる自動検出でつながる。
サーバー・UE とも待受・接続は 127.0.0.1 のみで済むので、Windows ファイアウォールの確認ダイアログは出ない想定（初回に出た場合は許可する）。

## 構成

| 場所 | 役割 |
|---|---|
| `Source/StylyNetSyncSample/NetSyncTestGameMode.*` | 既定 GameMode。レベルに `ANetSyncManager` が無ければスポーンし、`-NetSyncRoom=` `-NetSyncDiscoveryPort=` `-NetSyncServerAddress=` `-NetSyncOffline` `-NetSyncDebugLogs` で設定する。`-NetSyncAutoTest=<名前>` のときテスト床・テストオブジェクト・ランナーもスポーン |
| `Source/StylyNetSyncSample/NetSyncTestPawn.*` | 既定 Pawn（頭のカメラ・両手・`UNetSyncAvatarComponent`）。自動テスト時は頭を UTC 時刻の関数で動かす（Rig 基準で X=200+50·sin、Z=160 cm、Yaw=60·cos、周期 8 秒。Rig の位置は `-NetSyncTestY=`） |
| `Source/StylyNetSyncSample/NetSyncTestActors.*` | テスト用の移動床（`ManualFloorId=0x1234ABCD`、UTC 時刻の関数で X=±100 cm・Yaw=±20° に動く）とオブジェクト（`ManualObjectId=0x00ABCDEF`、所有中は `Y=100×clientNo` のパターンで動く） |
| `Source/StylyNetSyncSample/NetSyncTestRunner.*` | 台本の実行と構造化ログ（`LogStylyNetSyncTest: NSTEST event=...`）。Ready・clientNo・接続/切断・RPC・変数・所有権・床の乗降を出し、0.1 秒ごとに自分/リモートの頭・床を、0.05 秒ごとにオブジェクトを出す。`-NetSyncTestDuration=` 秒で自動終了 |
| `Config/DefaultEngine.ini` | 既定 GameMode と既定マップ（`/Engine/Maps/Entry`、`.umap` 不要） |
| `run_ue_e2e.py` | 全体のオーケストレーション・合否判定 |

動きのパターンはすべて UTC unix 時刻の関数（`NetSyncTestPattern.h` と `run_ue_e2e.py` の同じ式）なので、同期用の通信なしで Python 側が期待値を計算できる。
受信側の値は送信から遅れるため、「観測時刻の 0〜1.5 秒前のどこかの時刻の期待値と一致するか」で比較する（位置は 3 cm・ヨーは 2° 以内。
ワイヤの量子化は約 1.1 cm）。UE のログは RPC・変数の文字列を UTF-8 の 16 進で出すので、日本語・引用符・バックスラッシュ・空引数もバイト単位で比較できる。

## 検証項目

- (a) UE 2 台が別々の clientNo で Ready（自動検出で非既定ポートの公式サーバーにつながる）
- (b) 公式クライアントから見た UE の頭が、UE の既知パターンを Unity 座標（m・軸入れ替え）にしたものと一致
- (c) RPC: UE→UE・UE→公式クライアント・公式クライアント→UE（日本語・引用符・空引数）
- (d) Global / Client 変数が相互に見える（変更通知を含む）
- (e) UE B のリモートアバター（A の頭）が A の送った姿勢に追従。公式クライアントの姿勢が UE 側で Unity→UE 変換どおりに置かれる
- (f) オブジェクトの所有権（要求・解放・奪取）と姿勢が他方で見える。所有者交代ごとに、他方のコピーが新所有者の姿勢に一致するまでの時間（0.8 秒以内）と、新所有者の姿勢から後戻りする量（2 cm 以内）を判定する。しきい値は修正前の実測（収束 0.17〜1.12 秒、後戻り最大 26.7 cm）と修正後の実測（収束 0.2〜0.69 秒、後戻り 0 cm）の間で、描画遅延（約 0.3〜0.4 秒）と補間の収束（約 0.25 秒）を含む下限より余裕を持たせて決めた
- (g) 移動床: A が乗ると公式クライアントには `@system:movingFloor` と MovingFloorLocal フラグ・床ローカル姿勢が見え、B では B 自身の床に投影された姿勢で追従する。ローカルのリグが床に運ばれることも確認
- (h) UE を 1 台終了すると他方で `OnAvatarDisconnected`
- オフライン UE（サーバーなし）の Ready（clientNo 1）・RPC 折り返し・変数イベント
- 終了時の後片付け（サーバー・UE・Python の子プロセスと待受ポートが残っていないこと）

## 台本

```
公式クライアント: 先にルームへ入り、固定姿勢（Unity (1.0, 1.5, 2.0) m・Yaw 30°）を送る
UE A / UE B     : 互いと公式クライアントを認識して 3 秒後に開始（T0）
  共通           : RPC ue_hello（日本語・引用符入り）、Global g_<名前>、Client c_<名前>
  A              : T0+1 オブジェクト要求 / +7 解放 / +9 床に乗る / +21 降りる / +22 再要求 / +30 終了
  B              : A の解放後に要求して 4 秒所有 → 解放。A が再要求したら、所有中の A に対して要求（奪取）
オフライン UE   : サーバーなしで Ready・RPC・変数・所有権要求を実行して自動終了
```

## 注意

- 床が動くのは UTC 時刻の関数なので、複数プロセスの床は同じ位置になる（実運用では床の動きをアプリ側で同期する必要がある）。
- 公式サーバーの所有権は「要求は奪取（先着ではなく後着が勝つ）」の挙動なので、ハーネスはそれを前提にしている（ログに NOTE を出す）。
