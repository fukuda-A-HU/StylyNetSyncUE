# STYLY-NetSync UE クライアント 設計書

移植元: https://github.com/styly-dev/STYLY-NetSync （commit `f9ec825`, server v0.17.5, protocol v8, Apache-2.0）

## 基本方針

1. **サーバーは STYLY 公式の Python サーバー（`styly-netsync-server`）を無改造で使う。** UE クライアントは同じワイヤプロトコル v8 を話す。
2. **Unity クライアントと同じルームに混在できること**を目標とする。ワイヤ上の座標は Unity 空間（メートル、Y-up、左手系）のまま。UE 座標（センチ、Z-up、左手系）との変換は UE 層の境界だけで行う。
3. **ZeroMQ はライブラリを同梱せず、ZMTP 3.0（NULL メカニズム）を C++ で自前実装する。** Unity 版が使う NetMQ も libzmq を使わない純マネージド実装なので、同じ構造になる。必要なソケット型は DEALER×2（control / transform）と SUB×1（pub）だけ。ネイティブバイナリが要らないので、Win64・Android（Quest）・Mac・Linux へ同じコードで載る。
4. **コア層はエンジン非依存（std のみ）、UE 層は薄く保つ。** コア層は UE なしで g++ 単体ビルドでき、本物の STYLY サーバー・公式 Python クライアントとの相互接続を自動テストできる。

## ディレクトリ構成

```
StylyNetSyncUE/
  docs/DESIGN.md                      ← この文書
  Plugins/StylyNetSync/
    StylyNetSync.uplugin
    Source/StylyNetSync/
      StylyNetSync.Build.cs
      Public/                         ← UE 公開 API（ANetSyncManager, UNetSyncAvatarComponent ほか）
      Private/                        ← UE 層の実装
      Private/Core/                   ← エンジン非依存コア（std のみ）
        NetSyncWire.h/.cpp            ← BinarySerializer.cs + DataStructure.cs の移植（担当 A）
        NetSyncStreamSocket.h         ← 抽象 TCP ソケット IStreamSocket（担当 B）
        Zmtp.h/.cpp                   ← ZMTP 3.0 コーデック（sans-IO）と ZmtpSocket（担当 B）
        NetSyncClientCore.h/.cpp      ← ConnectionManager + MessageProcessor + RPC/NV/Object 管理のロジック（担当 C）
  Tests/Standalone/
    wire/                             ← シリアライザの Python 突き合わせテスト（担当 A）
    zmtp/                             ← ZMTP 相互接続テスト（担当 B）
    e2e/                              ← 本物のサーバー＋公式 Python クライアントとの E2E（担当 C）
```

## コア層（Private/Core）のコーディング規約 ― UE に入れても壊れないための制約

- C++17 の範囲で書く（UE 5.8 は C++20 でビルドするが、単体テストは g++ -std=c++17 でも通すこと）。std のみ使用。`<thread>` `<mutex>` は可。
- **例外・RTTI 禁止**（UE は無効でビルドする）。`throw` / `try` / `dynamic_cast` / `typeid` を使わない。失敗は戻り値で返す。
- 名前空間 `StylyNetSync::Wire` / `StylyNetSync::Net` / `StylyNetSync::Core` に入れる。グローバル名前空間に何も置かない。
- **UE のマクロ名と衝突する識別子を使わない**: `check`, `verify`, `ensure`, `TEXT`, `PI`, `INDEX_NONE`, `UE_LOG`, `TCHAR`, `IN`, `OUT`, `CONSTEXPR`, `FORCEINLINE`, `min`/`max` マクロ（`std::min` は `(std::min)(a, b)` と書く）。
- **変数のシャドーイング禁止**（UE5 はエラー扱い）。暗黙の縮小変換もしない（`static_cast` を明示）。未使用変数・未使用引数を残さない。
- プラットフォーム依存ヘッダ（`<sys/socket.h>`, `<winsock2.h>` 等）をコアに含めない。ソケットは `IStreamSocket` 経由でのみ触る。POSIX 実装はテスト側（Tests/Standalone）に置く。
- ログはコールバック（`std::function<void(int Level, const std::string&)>`）で外へ出す。`printf` を直接呼ばない。
- UE の Unity Build で複数 .cpp が連結されても衝突しないよう、.cpp 内のファイルローカル関数は名前空間内の無名名前空間に入れ、ファイル間で名前が重ならないようにする（例: `namespace StylyNetSync { namespace Wire { namespace { ... } } }`）。
- コメントは英語（移植元の規約に合わせる）。移植元のファイル名をファイル先頭コメントに書く（Apache-2.0 の改変表示）。

## ワイヤ仕様の要点（詳細は移植元ソースが正）

- ソケット: client は control DEALER → `tcp://server:5555`、transform DEALER → `:5557`、SUB → `:5556`。DEALER には Identity を設定しない（ROUTER 側が採番）。
- DEALER の送受信は 2 フレーム `[roomId(UTF-8), payload]`。SUB は roomId を prefix 購読し、トピックが **roomId と完全一致**なら avatar（ルーム姿勢）、**roomId + "\0obj"** なら object として扱う。それ以外は捨てる。
- 接続直後に `MSG_CLIENT_HELLO(19)` を control で送り、サーバーから `MSG_DEVICE_ID_MAPPING(6)` で clientNo を受け取る。
- ディスカバリ: UDP ブロードキャスト `STYLY-NETSYNC-DISCOVER` → 応答 `STYLY-NETSYNC3|controlPort|transformPort|pubPort|restApiPort|serverName`（ポート 49999）。TCP でも同ポートで同じ応答を返す。
- プロトコル v8 の定数・量子化・クォータニオン圧縮は `binary_serializer.py` / `BinarySerializer.cs` の先頭定数ブロックが正。

## 座標変換（UE 層の境界でのみ行う）

Unity（x=右, y=上, z=前, m）↔ UE（X=前, Y=右, Z=上, cm）。どちらも左手系で、軸の対応は偶置換（回転）なので符号反転は不要。

```
Wire(Unity).x = UE.Y / 100     UE.X = Wire.z * 100
Wire(Unity).y = UE.Z / 100     UE.Y = Wire.x * 100
Wire(Unity).z = UE.X / 100     UE.Z = Wire.y * 100
Quat: Wire(x,y,z,w) = (UE.Y, UE.Z, UE.X, UE.W)    UE(X,Y,Z,W) = (Wire.z, Wire.x, Wire.y, Wire.w)
Yaw（Unity の Y 軸回りの角度）= UE の Z 軸回りの角度（同符号）
```

## 移植範囲

| 区分 | Unity 側 | UE 側 | フェーズ |
|---|---|---|---|
| 接続・再接続・HELLO・clientNo 採番 | ConnectionManager / MessageProcessor | Core + ANetSyncManager | 1 |
| サーバー自動検出（UDP/TCP） | ServerDiscoveryManager | ANetSyncManager（UDP は FSocket） | 1 |
| アバター姿勢同期（頭・両手・Virtual・物理姿勢/移動量） | NetSyncAvatar / TransformSyncManager / AvatarManager | UNetSyncAvatarComponent + リモートアバター自動スポーン | 1 |
| 補間（スムージング） | NetSyncSmoothing / NetSyncTransformApplier | UE 層 | 1 |
| RPC（全体・個別・複数宛先、レート制限） | RPCManager | Core + ANetSyncManager | 1 |
| Network Variables（Global / Client / Clear） | NetworkVariableManager | Core + ANetSyncManager | 1 |
| ステルスモード | HELLO / PoseFlags | Core + ANetSyncManager | 1 |
| オブジェクト同期＋所有権 | NetSyncObject / ObjectSyncManager | UNetSyncObjectComponent | 1 |
| バージョン不一致通知 | Information / OnVersionMismatch | ANetSyncManager | 1 |
| Moving Floor（移動床） | NetSyncMovingFloor / MovingFloorManager / NetSyncTransformApplier（床経路） | Core（NetSyncMovingFloor・補間器の再投影）+ UNetSyncMovingFloorComponent | 2 |
| システム用クライアント変数（`@system:`） | NetworkVariableManager | Core | 2 |
| Human Presence 表示 | HumanPresenceManager | ANetSyncManager + ANetSyncDefaultHumanPresence | 2 |
| ハンドポーズ正規化・手のトラッキング喪失／復帰 | HandPoseNormalizer / NetSyncAvatar | FNetSyncHandPoseNormalizer（状態機械）+ IHandTracker | 2 |
| 胴体推定 | BodyTransformSolver | UNetSyncBodyTransformSolverComponent | 2 |
| バッテリー残量同期 | NetSyncManager | ANetSyncManager | 2 |
| オフラインモード | OfflineConnectionManager ほか各分岐 | Core（bOfflineMode）+ ANetSyncManager | 2 |
| エディタから公式サーバー起動・Manager 追加 | StartPythonServer(Window) / AddNetSyncManager | StylyNetSyncEditor モジュール | 2 |
| iOS ローカルネットワーク権限 | iOSInfoPlistLocalNetwork | UPL（StylyNetSync_IOS_UPL.xml） | 2 |
| 独自インスペクタ | *Editor.cs | 移植しない（Details パネルで代替） | — |
| Meta OVR リグ連携 | OvrCameraRigBridge | 移植しない（Unity 固有） | — |
