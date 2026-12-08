# STYLY-NetSync for Unreal Engine 5.8（非公式移植）

[STYLY-NetSync](https://github.com/styly-dev/STYLY-NetSync)（LBE 向け XR マルチプレイ同期フレームワーク）の **クライアントを Unreal Engine 5.8 へ移植**したプラグインです。

- **サーバーは STYLY 公式の Python サーバー（`styly-netsync-server` 0.17.5）を無改造で使います。**
- ワイヤプロトコル v8 をそのまま話すので、**Unity クライアントと UE クライアントが同じルームに混在できます**。座標（Unity: m・Y-up ⇔ UE: cm・Z-up）はプラグイン内部で自動変換します。
- ZeroMQ はライブラリを同梱せず、ZMTP 3.0 を C++ で自前実装しています。Unity 版が NetMQ（純 C# 実装）を使うのと同じ考え方です。ネイティブバイナリが要らないので、Win64・Android（Quest）・Mac・Linux へ同じコードで載ります。

移植元: commit `f9ec825`（2026-10-22）／ Apache-2.0。改変表示は `Plugins/StylyNetSync/NOTICE` を参照してください。

## どこまで同じものか

| 機能 | Unity 版 | この UE 版 |
|---|---|---|
| サーバー接続・自動再接続・HELLO・clientNo 割り当て | ✅ | ✅ |
| サーバー自動検出（localhost → キャッシュ IP → UDP ブロードキャスト／TCP /24 スキャン） | ✅ | ✅ |
| アバター姿勢同期（頭・両手・Virtual・物理姿勢・XR Origin 移動量） | ✅ | ✅ `UNetSyncAvatarComponent` |
| 送信ポリシー（SendRate 上限・変化時のみ・アイドル時 1Hz） | ✅ | ✅ |
| 受信姿勢の補間（ジッタバッファ・時刻推定） | ✅ | ✅ 移植元 C# とティック単位で一致を確認 |
| リモートアバターの自動生成・破棄 | ✅ Prefab | ✅ `RemoteAvatarClass`（既定はアセット不要の簡易アバター） |
| RPC（全体・単一宛先・複数宛先・レート制限） | ✅ | ✅ |
| Network Variables（Global / Client / Clear・変更通知・初期同期） | ✅ | ✅ |
| ステルスモード | ✅ | ✅ |
| オブジェクト同期＋所有権（要求・解放・移譲・拒否） | ✅ `NetSyncObject` | ✅ `UNetSyncObjectComponent` |
| バージョン不一致通知 | ✅ | ✅ |
| Moving Floor（移動床。乗車・下車、床ローカル姿勢の送受信、リグ追従） | ✅ | ✅ `UNetSyncMovingFloorComponent`（受信側の再投影は移植元 C# と一致を確認） |
| Human Presence 表示 | ✅ | ✅ `HumanPresenceClass`（既定はアセット不要の円柱） |
| ハンドポーズ正規化・ハンドトラッキング喪失／復帰イベント | ✅ XR Hands | ✅ UE の `IHandTracker`（手首キーポイント） |
| 胴体推定（BodyTransformSolver） | ✅ | ✅ `UNetSyncBodyTransformSolverComponent` |
| バッテリー残量同期 | ✅ | ✅ |
| オフラインモード | ✅ | ✅ |
| エディタから公式サーバーを起動するウィンドウ（uvx） | ✅ | ✅ Tools > STYLY NetSync |
| エディタで NetSyncManager をシーンに追加 | ✅ | ✅ Tools > STYLY NetSync |
| iOS のローカルネットワーク権限 | ✅ | ✅ UPL で Info.plist に追加 |
| 独自インスペクタ（Manager / Avatar / Object / Floor） | ✅ | ➖ UE 標準の Details パネルで代替 |
| Meta OVR カメラリグとの連携 | ✅ | ➖ Unity 固有のため対象外 |

使い方は [docs/USAGE.md](docs/USAGE.md)、設計は [docs/DESIGN.md](docs/DESIGN.md) を参照してください。

## 構成

```
Plugins/StylyNetSync/Source/StylyNetSync/
  Public/            UE の公開 API（ANetSyncManager, UNetSyncAvatarComponent, UNetSyncObjectComponent, ...）
  Private/           UE 層の実装
  Private/UE/        FSocket 実装・デバイス ID・ネットワークスレッド・座標変換
  Private/Core/      エンジン非依存コア（std のみ。UE なしで単体ビルド・テスト可能）
    NetSyncWire       プロトコル v8 シリアライザ（BinarySerializer.cs の移植）
    Zmtp              ZMTP 3.0 の DEALER / SUB（NetMQ の代替）
    NetSyncClientCore 接続・RPC・NV・オブジェクト・名簿（ConnectionManager ほかの移植）
    NetSyncDiscovery  サーバー自動検出（ServerDiscoveryManager.cs の移植）
    NetSyncSmoothing  受信姿勢の補間（NetSyncSmoothing.cs ほかの移植）
Tests/Standalone/    コアの単体・相互接続テスト（Linux + g++ + Python）
StylyNetSyncSample.uproject + Source/  プラグインを有効にした最小の C++ サンプルプロジェクト
```

## 検証状況

| 対象 | 方法 | 結果 |
|---|---|---|
| シリアライザ | 公式 `binary_serializer.py` と 9,446 ケースを突き合わせ。不正入力 190 万件のファズを ASan/UBSan 付きで実行 | 全ケースでデコード一致。バイト列の差 158 件は float32/64 の丸め（±1 LSB）と、C#/Python で既知の ±180° の扱いの差で、いずれも原因を特定済み |
| ZMTP | 本物の libzmq 4.3.5（pyzmq）の ROUTER/PUB/XPUB と相互接続。再接続・HWM・1MB フレーム・6 万件の順序も確認 | 全件合格 |
| クライアントコア | **公式サーバー＋公式 Python クライアント**と同じルームで E2E（16 シナリオ・234 項目。移動床とオフラインを含む）。50 台シミュレータの負荷あり。ASan と TSan でも一部を実行。全シナリオを 6 回連続で実行 | 全件合格 |
| サーバー自動検出 | 公式サーバーに対して UDP・TCP・キャッシュ・スキャンの各経路、非互換応答、リーク | 全件合格 |
| 補間・移動床 | 移植元 `NetSyncSmoothing.cs`・`NetSyncTransformApplier.cs`・`MovingFloorManager.cs` を無改変で .NET 実行し、C++ と 38,159 ティック＋床管理の出力 1,294 件を比較 | 一致（最大誤差 約 4.5e-9） |
| 移動床・オフライン（単体） | 床 ID の文字列化とパース（.NET 特有の挙動を含む）、床ローカル化の往復、オフライン時の RPC と変数 | 267 項目＋107 項目、全件合格 |
| コアの移植性 | 全スイートを C++17 と C++20 の両方で実行。clang/libc++ で x86_64-windows・aarch64-linux・aarch64-macos 向けに `-Wpedantic -Wshadow-all -Wconversion` | 全件合格・警告ゼロ |
| エディタのサーバー起動 | 生成した `uvx` コマンドと PowerShell 起動スクリプトを Windows で実行 | 公式サーバー 0.17.5 の起動を確認 |
| **UE 層のビルド** | UE 5.8.4 + VS 2022（MSVC 19.44.35225）で、ランタイム・エディタ・サンプルの各モジュールを Development Editor ビルド | 警告ゼロで成功 |
| **UE の Automation テスト** | `StylyNetSync.Coordinates` / `HandPoseNormalizer` / `MovingFloor` をヘッドレス実行 | 3 件すべて成功 |
| **UE 実クライアントの E2E** | `Tests/UE/run_ue_e2e.py`。UE を `-game -nullrhi` で 2 台＋オフライン 1 台起動し、公式サーバー 0.17.5 と公式 Python クライアントを同じルームに入れて検証（自動検出、姿勢と座標変換、RPC、変数、オブジェクト所有権、移動床、切断検知、オフライン） | 3 回連続合格（64 項目）。位置誤差は最大 0.6 cm（量子化の範囲内） |

### UE でのビルドと検証の手順

1. UE 5.8 と Visual Studio 2022 を入れる。Visual Studio には UE 5.8 の推奨コンポーネントが必要で、特に **.NET Framework 4.6 以上の SDK** と **MSVC 14.44.35211 以降**が要る。一覧はエンジン付属の `Engine/Config/Windows/Windows_SDK.json` にある。
2. `StylyNetSyncSample.uproject` を右クリックして「Generate Visual Studio project files」を実行し、Development Editor でビルドする。コマンドで行うなら `Build.bat StylyNetSyncSampleEditor Win64 Development -Project=<uproject>` でよい。
3. Automation テストを実行する（Session Frontend で `StylyNetSync`、またはコマンドラインで `-ExecCmds="Automation RunTests StylyNetSync; Quit"`）。
4. 実クライアントの E2E を実行する: `uv run --no-project --with styly-netsync-server==0.17.5 --with psutil python Tests\UE\run_ue_e2e.py`（詳細は [Tests/UE/README.md](Tests/UE/README.md)）。

### まだ確認していないこと
次は XR 実機や Unity クライアント、他の OS が必要なため未確認です。
- XR 実機（Quest など）での動作。特にハンドトラッキングの手首姿勢（トラッキング空間からワールドへの変換）と、Unity クライアントとの手の軸の一致
- Unity クライアントと同じルームに入れたときの見え方（ワイヤ上の互換性は、公式 Python クライアントとの E2E で確認済み）
- macOS と Linux でエディタからサーバーを起動したときの外部ターミナル
- Android（Quest）・iOS・Mac・Linux 向けのパッケージビルド

### 既知の挙動
- オブジェクトの所有者が替わると、他のクライアントのコピーが新所有者の姿勢に追いつくまで 0.13〜0.69 秒かかる（8 回の E2E 実行、計 16 回の交代の実測。描画遅延の約 0.3〜0.4 秒と補間の収束を含む）。後戻りは検出されなかった。補間はサーバー時刻で順序付けている（Unity は seq。差異は [docs/USAGE.md](docs/USAGE.md) の「未対応・既知の差異」）。定常状態の誤差は 0.1 cm 以下。
- 移動床に乗った直後は、床ローカル姿勢（transform チャネル）が床 ID の変数（control チャネル）より先に届くことがある。その場合は警告が 1〜2 回出て、直前の姿勢を保持したまま回復する。
- 公式サーバーの所有権は奪取方式で、他人が所有中でも要求すれば移る（拒否されるのは、所有者がいないときの解放などに限られる）。

## コアのテストを自分で回す（Linux）

```bash
python3 -m venv ~/netsync-venv
~/netsync-venv/bin/pip install styly-netsync-server==0.17.5
SER=$(~/netsync-venv/bin/python -c "import styly_netsync,os;print(os.path.dirname(styly_netsync.__file__))")/binary_serializer.py
cd Tests/Standalone
make -C wire test SERIALIZER="$SER"
make -C zmtp test VENV=~/netsync-venv
make -C discovery test VENV=~/netsync-venv
make -C smoothing test            # dotnet があれば make -C smoothing crosscheck も実行できる
make -C floor test
make -C offline test
make -C e2e test VENV=~/netsync-venv
```

ポートは 26000〜28999 番台を使います。

## ライセンス

Apache License 2.0（移植元と同じ）。[Plugins/StylyNetSync/LICENSE](Plugins/StylyNetSync/LICENSE) と [Plugins/StylyNetSync/NOTICE](Plugins/StylyNetSync/NOTICE) を参照してください。
