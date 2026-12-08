# STYLY NetSync UE プラグイン 使い方

対象: Unreal Engine 5.8 / STYLY-NetSync server v0.17.5（プロトコル v8）

## 1. 導入手順

付属のサンプル（`StylyNetSyncSample.uproject`）は最小の C++ プロジェクトで、そのままビルドして試せる:

1. 前提: Visual Studio 2022 の「C++ によるゲーム開発」ワークロード（UE 5.8 の推奨ツールセット）と UE 5.8。
2. `StylyNetSyncSample.uproject` を右クリック > 「Generate Visual Studio project files」でソリューションを作る。
3. `StylyNetSyncSample.sln` を開き、構成 `Development Editor` / プラットフォーム `Win64` で `StylyNetSyncSample` をビルドする（または `.uproject` をダブルクリックして、ビルドを促すダイアログで「はい」）。
4. エディタが開いたら「編集 > プラグイン」で `STYLY NetSync (Unofficial UE Port)` が有効なことを確認する。

自分のプロジェクトに入れる場合:

1. `Plugins/StylyNetSync` フォルダをプロジェクトの `Plugins/` に置く（プロジェクトが C++ プロジェクトであること。Blueprint のみの場合は「ツール > 新規 C++ クラス」で C++ 化する）。
2. `.uproject` を右クリック > 「Generate Visual Studio project files」→ ビルド（Development Editor）。
3. エディタを開き、「編集 > プラグイン」で `STYLY NetSync (Unofficial UE Port)` が有効になっていることを確認（再起動が必要な場合あり）。
4. **エディタ設定**: 「編集 > エディタの環境設定 > 一般 > パフォーマンス」の **「バックグラウンド時に CPU 使用を抑える」を OFF**。ON のままだと、フォーカスの無い PIE ウィンドウの通信が間引かれる（Unity の `runInBackground` 相当）。

## 2. レベルのセットアップ

1. レベルに **`NetSync Manager`**（`ANetSyncManager`）を **1 つだけ**置く（2 つ目は警告して自動破棄）。
   - `Room Id`: 同じ値のクライアント同士が見える。
   - `Server Address`: 空なら LAN 上のサーバーを自動検出（UDP ブロードキャスト、ポート 49999）。指定する場合は **IP アドレスを推奨**（ホスト名は名前解決が同期処理で、解決中にゲームスレッドが止まることがある。ポートは既定 5555/5556/5557 固定）。
   - `Remote Avatar Class`: 既定は `NetSync Default Remote Avatar`（球の頭・立方体の手・頭上に clientNo）。`NetSyncAvatarComponent` を含む独自アクタに差し替え可能。空にすると他人を表示しない。
   - `Stealth Mode`: 自分のアバターを送らず観測のみ。**ローカルアバター（`NetSync Avatar`）が無い間は常にステルス**になる（Unity の「Local Avatar Prefab 未設定でステルス」相当。起動後約 1 秒待ってから接続する。**オフラインモードでは `Stealth Mode` の設定だけで決まり**、ローカルアバターの有無では自動ステルスにならず待ちもしない）。ステルスにしないとポーズも HELLO も送られず、サーバーに 5 秒で削除されるため、この挙動は無効化できない（旧 `Stealth When No Local Avatar` は廃止）。
2. VR Pawn（または自分を表すアクタ）に **`NetSync Avatar`**（`UNetSyncAvatarComponent`）コンポーネントを追加し、詳細パネルで指定:
   - `Head Reference`: 頭（通常は VR カメラ）。空ならオーナーの CameraComponent、それも無ければプレイヤーカメラ視点。
   - `Right Hand Reference` / `Left Hand Reference`: モーションコントローラ等。**`Motion Controller` の `Motion Source` は `LeftAim` / `RightAim`** にする。Unity 版は OpenXR の aim pose（pointer）を送るため、`Left` / `Right`（grip）のままだと Unity クライアントとの混在時に手が数 cm・数十度ずれて見える。
   - `Virtual Transform References`: 追加で同期したい物（持ち物など）。**数と順序を全クライアントで揃える**。
   - `Tracking Origin Reference`: 移動（ロコモーション）で動かす基準コンポーネント（Unity の XR Origin）。空なら Head の親。起動後最初の姿勢を「初期姿勢」として記憶する。
   - Blueprint から指定する場合は `Set Body Parts` を BeginPlay の前後で呼ぶ。
3. 同期したい物体には **`NetSync Object`**（`UNetSyncObjectComponent`）を追加（後述）。

## 3. サーバー起動と PIE での確認

```
pip install styly-netsync-server
styly-netsync-server
```

PIE: 「再生オプション > プレイヤー数」を 2 以上、「1 つのプロセスで実行」を ON（既定）にして再生。各 PIE クライアントはデバイス ID に `-pieN`（N=PIE インスタンス番号）が付くので衝突しない。ログカテゴリは `LogStylyNetSync`。

- **Play As Client**（ネットモードを「Play As Client」にした PIE）: エディタ内に作られる専用サーバーのワールドでは接続しない（クライアント側のワールドだけが接続する）。
- **マルチプロセス PIE**（「1 つのプロセスで実行」OFF）とスタンドアロンの多重起動: 保存フォルダが共有されるため、コマンドラインに `-MultiprocessId=<n>` があればデバイス ID に `-mp<n>` を付ける（UE がマルチプロセス PIE で付与する引数。環境によって付かない場合は下の手動指定を使う）。
- 別プロセスで複数クライアントを手動起動する場合は、コマンドラインで区別する: `-NetSyncDeviceSuffix=B` または `-NetSyncDeviceId=任意の文字列`。
- **一時停止中も同期は続く**: ゲームを一時停止（Pause）しても、ポーズの送信・受信・RPC は止まらない（止まるとサーバーが 5 秒で切断するため）。
- **アバター無しはステルス**: ローカルの `NetSync Avatar` が無いクライアントは自動でステルス（他人には見えない、他人は見える）で接続する。

デスクトップ PIE（HMD 無し）では、手は頭からの固定オフセットで送信される（`Use Desktop Hand Fallback`）。

## 4. Blueprint からの利用

取得: `Get NetSync Manager`（World Context 付き）。

- **RPC**: `Rpc`（全員）/ `Rpc To Client` / `Rpc To Clients`（宛先配列。空なら全員）、受信は `On RPC Received (SenderClientNo, FunctionName, Args)`。自分の `Rpc` もサーバー経由で自分に届く。`Configure Rpc Limit` でレート制限（既定 30 回/秒）。`@system:` で始まる関数名は予約。
- **変数**: `Set/Get Global Variable`、`Set Client Variable`（自分）/ `Set Client Variable For Client`（宛先指定）、`Get Client Variable` / `Get Client Variable For Client`、`Clear My Client Variables`、`Get All Global Variables` / `Get All Client Variables`。変更通知は `On Global Variable Changed` / `On Client Variable Changed`（アバター単位は `NetSync Avatar` の `On Client Variable Changed`）。名前 1〜64 文字、値 0〜1024 文字、100 個まで。接続前に呼んだ RPC・変数操作は接続後に送られる。
- **クライアント情報**: `Get Client No`、`Get Device Id`、`Get Alive Clients`、`Is Client Stealth Mode`、`Get Client No By Device Id`、`Get Device Id By Client No`。
- **状態/イベント**: `Is Ready`、`Has Server Connection`、`Has Handshake`、`On Ready`、`On Avatar Connected/Disconnected`、`On Version Mismatch`、`Set Room Id`（ルーム切替）。
- **オブジェクト所有権**: `NetSync Object` の `Request Ownership` / `Release Ownership` / `Is Owned By Me` / `Get Owner Client No`、イベント `On Ownership Changed (New, Previous)` / `On Ownership Rejected (CurrentOwner, ReasonCode)`。所有者のアクタ（ルート）の位置・回転が他クライアントへ補間付きで同期される。未所有の間はローカルの物理・ゲームロジックが動かす。物理シミュレーションする物体は、非所有者側で物理を止める等の対処をゲーム側で行う。

## 5. Unity クライアントとの混在

- **座標は自動変換**: ワイヤ上は Unity 空間（m, Y-up）、UE 側はコンポーネント境界で cm, Z-up に変換する（ユーザーは意識不要）。ただし両者のワールド原点・向きが一致するようにレイアウトすること（UE の +X は Unity の +Z に対応）。
- **ObjectId は手動で揃える**: UE の自動 ID は「コンポーネントのパス名のハッシュ」で、Unity の GlobalObjectId ハッシュとは一致しない。混在させる物体は `Manual Object Id` を ON にして Unity 側（NetSyncObject の Manual ObjectID）と同じ非ゼロ値を入れる。ランタイムでスポーンするアクタも手動 ID が必須。
  - `Manual Object Id` は int32 のため、Unity の uint ID が `0x80000000` 以上なら**負数で入力**する（例: `0xFFFFFFFF` は `-1`、`0x80000000` は `-2147483648`）。
  - **ワールドパーティション（World Partition）のセルや Level Instance 配下**のアクターは、PIE とパッケージ版でパス名が変わり得るため、自動 ID が一致しない恐れがある。手動 ID を推奨（該当しそうな場合は実行時に警告を 1 回出す）。
  - 自動 ID のパス名からは `UEDPIE_<n>_`（PIE 接頭辞）を全て除いてハッシュするので、PIE とパッケージ版で揃う。
- **Virtual の数と順序を揃える**: 両クライアントで同数・同順序にする（多い側の余りは無視される）。
- 手の表示/非表示、ステルス、RPC、変数はそのまま互換。リモートアバターの手の表示を切り替えても、手の子コンポーネントの元の可視状態は保たれる。
- **移動床（Moving Floor）も混在できる**: 床に乗った相手の姿勢は床ローカル座標で届き、こちらのレベルにある同じ ID の床（`NetSync Moving Floor`）を通してワールドへ戻す。**床の ID を Unity 側と揃える**こと（`Manual Floor Id`、後述の「移動床」の節）。ID が未登録の間は、床ローカルの値をワールド座標として適用せず、直前の姿勢のまま保持する（警告ログを 1 回出す）。

## 6. 既知の制約

- サーバーを自動検出して接続した後にサーバーの IP が変わった場合の再検出は未対応（再起動が必要）。
- ObjectId のハッシュ衝突時は後から登録した側が同期に参加しない（エラーログは 1 回、登録は 5 秒おきに再試行）。手動 ID で回避。
- 所有権の要求は、接続前・Ready 前なら Ready まで保留して送る。保留できない場合は警告ログを出し、`On Ownership Rejected`（理由コード 100 = 有効な Manager が無い、101 = 保留キューが満杯）が発火する。
- `Set Room Id` をコールバック（`On RPC Received` など）の中で呼んだ場合、切り替えは同じ放送の処理が終わった後に実行される。
- 1 ワールドに 1 つの Manager、1 つのローカル `NetSync Avatar`。

## Human Presence・ハンドトラッキング・バッテリー・胴体推定・モバイル権限

### Human Presence（他人が実際に立っている位置の表示）

Unity の `HumanPresenceManager` の移植。リモートクライアントごとに、その人の**物理姿勢**（トラッキング原点基準の実位置。仮想移動は含まない。向きはヨーのみ）にアクターを出す。

- `NetSync Manager` の **`Human Presence Class`** に、表示するアクタのクラスを指定する。**空なら無効**（Unity の「Human Presence Prefab 未設定」と同じ）。アセット不要の既定として **`NetSync Default Human Presence`**（`ANetSyncDefaultHumanPresence`、直径 40 cm・高さ 170 cm の円柱）を選べる。
- 自分自身・ステルスのクライアントには出さない。切断・ルーム変更・サーバー接続の喪失で破棄する。最初の姿勢が届くまでは非表示。
- 補間はアバターの物理姿勢チャンネルと同じ設定（Unity と同じ）。
- アクタの原点は頭の高さに置かれる。独自クラスを作る場合は、メッシュを原点より下（床側）に伸ばすこと。
- 移動床に乗っているクライアントの Presence も Unity と同じに動く: 床ローカル姿勢ではなく、滑らかにした**物理姿勢**（床に運ばれない実際の立ち位置、ヨーのみ）へ補間なしで直接置く。床を解決できない間は動かさない。

### ハンドポーズ正規化と手のトラッキング喪失・復帰イベント

Unity の `HandPoseNormalizer` と `NetSyncAvatar` の手まわりの移植。`NetSync Avatar`（ローカルアバター）で働く。

- OpenXR のハンドトラッキングが手を「追跡中」と報告している間、**手首ジョイントの姿勢**を同期する手の姿勢に使う（プラットフォームごとの差を吸収した姿勢）。コントローラー使用時は従来どおり手コンポーネントの姿勢を送る。
- ハンドトラッカーの取得は `IHandTracker`（HeadMountedDisplay モジュールのモジュラー機能）経由。**エンジンの OpenXR Hand Tracking プラグイン、または各 HMD ベンダーのプラグインを有効にする**こと（無ければ何も変わらない）。HMD が有効でない PIE（デスクトップ）では動かない。
- 状態機械は Unity と同じ: 追跡中 → 追跡が途切れたら 3 フレーム待って確認 → コントローラーが追跡中ならコントローラーモード（イベントなし）、そうでなければ「喪失」（イベントを出し、手を頭相対の位置に保持）。追跡が戻れば「復帰」。手首の姿勢が 0.1 秒間まったく変わらない場合も喪失扱い（この判定はトラッキング空間の姿勢で行うので、ロコモーションや移動床でリグが動いている最中でも誤判定しない）。
- **喪失中・確認中にコントローラーが追跡中になったら、すぐコントローラーモードへ移る**（手を下ろしてコントローラーを持つ操作）。保持姿勢の出力をやめ、手を有効に戻す。喪失イベントを出していた場合は「復帰」イベントを出して対にする（確認中だった場合は何も出さない）。
- ハンドトラッカーの手首姿勢は**トラッキング空間**で返ってくるため、`IXRTrackingSystem::GetTrackingToWorldTransform` を掛けてワールド空間にしてから、送信・手コンポーネントへの適用・喪失中の頭相対の保持に使う。
- `NetSync Avatar` のイベント（Blueprint で割り当て可能）:
  - **`On Hand Tracking Lost (Hand)`**: ハンドトラッキングの本当の喪失（コントローラーへの持ち替えでは出ない）。喪失した手は送信ポーズで無効になり、リモート側で非表示になる。
  - **`On Hand Tracking Restored (Hand)`**: 追跡中になった（初回の取得を含む）。
  - `Hand` は `EControllerHand`（`Left` / `Right`）。
- プロパティ: **`Enable Hand Pose Normalizer`**（既定 オン。Unity と同じ）、**`Apply Normalized Pose To Hand Components`**（既定 オン。追跡中の手コンポーネントを手首姿勢へ、喪失中は頭相対の保持姿勢へ動かす。Unity の normalizer が手の Transform を動かすのと同じ。手コンポーネントを触られたくなければオフ）。
- 手の有効フラグは `Set Hand Pose Valid` でも手動で切り替えられる。

### バッテリー残量の同期

`NetSync Manager` の **`Sync Battery Level`**（既定 オン）。接続が Ready になった直後と 60 秒ごとに、クライアント変数 **`BatteryLevel`** を設定する。値は Unity と同じ形式で、0〜1 の小数 2 桁（例 `0.85`）。バッテリー情報が無いプラットフォーム（バッテリーの無い Windows PC など）は `N/A`。Windows は、エンジンのバッテリー残量が -1 を返したときに `GetSystemPowerStatus` で補う（ノート PC などで取れる）。他クライアントは `Get Client Variable For Client("BatteryLevel", ClientNo, ...)` や `On Client Variable Changed` で読める。

### 胴体推定（NetSync Body Transform Solver）

Unity の `BodyTransformSolver` の移植。`NetSync Body Transform Solver` コンポーネントを `NetSync Avatar` と同じアクタに追加する（ローカル・リモートどちらのアバターにも使える）。

- **Estimated Body**: 頭のワールド位置から縦に `Body Offset Z`（既定 20 cm）下げ、ヨーだけの向きで、指定したシーンコンポーネント（`Body Reference`）を動かす。
- **Calculated Ground Center**: 頭の位置から「物理姿勢の高さ」を引いた、リグの床の点。向きは物理姿勢のヨー。指定したシーンコンポーネント（`Ground Center Reference`）を動かす。仮想移動の影響を受けない。
- `Net Sync Avatar Reference` は詳細パネルのコンポーネントピッカーで、同じアクタの `NetSync Avatar`（または `Other Actor` 経由で別アクタのもの）を選べる。空なら同じアクタの最初の `NetSync Avatar` を使う。Blueprint からは `Set Net Sync Avatar` でも指定できる。
- アバターの姿勢適用の**後**に動く。移動床に乗ったリモートアバターは、フレームの最後に床の再投影で姿勢が変わるので、その後でもう一度推定する（Unity は BodyTransformSolver が MovingFloorLateApplier の後に動く）。Blueprint からは `Set Targets` で動かす対象を指定できる。
- `NetSync Default Remote Avatar` には、このコンポーネントで動く胴体（円柱）が付いている。

### モバイルのネットワーク権限

- **iOS**: `Info.plist` に `NSLocalNetworkUsageDescription`（ローカルネットワーク使用の説明文）を、プラグイン同梱の UPL（`StylyNetSync_IOS_UPL.xml`）が自動で追加する。Unity 版（`iOSInfoPlistLocalNetwork`）と同じキーだけで、Bonjour の宣言は不要（iOS のサーバー検出は TCP のサブネットスキャン）。プロジェクト設定の「Extra PList Data」で同じキーを設定済みなら、重複を避けるためどちらかを外す。文言を変えたいときは UPL の `<string>` を編集する。
- **Android**: `INTERNET` 権限を UPL（`StylyNetSync_Android_UPL.xml`）が追加する。UDP ブロードキャストでのサーバー検出は、返信がユニキャストのためこれ以外の権限（`ACCESS_WIFI_STATE`、マルチキャストロック）を必要としない。
- UPL はプラグインの `Build.cs` が iOS（visionOS を含む）/ Android ビルドのときだけ登録する。visionOS は iOS と同じ `Info.plist` のキーを使うので、同じ UPL を登録する（プラットフォーム名の文字列比較。visionOS 用の UPL 登録名がエンジン版で異なる場合は未検証）。

## 7. 未対応・既知の差異

Unity 版のランタイム機能（Moving Floor、オフラインモード、Human Presence、ハンドトラッキング、バッテリー同期を含む）は移植済みで、未対応の機能は無い。エディタからのサーバー起動は下の「エディタからサーバーを起動」を参照。Unity 版との既知の差異:

- **ObjectId / FloorId の自動採番**: Unity はエディタが GlobalObjectId から採番して保存するが、UE はコンポーネントのパス名のハッシュを実行時に計算する。Unity と混在する物体・床は手動 ID で揃える。
- **移動床の再接続**: 再接続後（`On Ready` が再び発火したとき）、床に乗っていれば `@system:movingFloor` を送り直す（Unity は送り直さない）。
- **移動床の乗車（`Board Local Avatar`）**: Unity は XR リグを自動で見つけられないと失敗するが、UE のローカルアバターは最初の Tick で登録されるため、リグは遅延解決し、見つからなければ警告を 1 回出して乗車自体は成功させる。
- **オブジェクトの補間の順序付け**: 他クライアントが所有するオブジェクトの姿勢は、サーバー時刻（`pose_time`）で順序付けて補間する（Unity は送信側の `pose_seq` で順序付ける）。`pose_seq` は所有者ごとに別の値から始まるため、seq で並べると所有者交代の直後に新所有者の姿勢が「古い」と判定されて捨てられ、オブジェクトが止まって見える。UE は所有者が替わっても旧所有者の最後の姿勢の再配信を重複として捨て、新所有者の最初の姿勢を遅延推定に使わない。バッファを空にするのは、自分が所有者になる／でなくなるとき、解放されたとき、解放されたオブジェクトを取得したときに限る。
- **オフラインモードの開始**: ローカルアバターの登録待ち（約 1 秒）をしない（どこにも送信しないため）。ステルスも `Stealth Mode` だけで決まる。

## 移動床（Moving Floor）

Unity の `NetSyncMovingFloor` / `MovingFloorManager` の移植。LBE の動く床・乗り物の上に乗っている人の姿勢を、床ローカル座標で送受信する。床の上の人が他クライアントから見て床と一緒に動き、床を降りるとワールド座標に戻る。

### セットアップ

1. 動く床のアクタ（床として扱うルート）に **`NetSync Moving Floor`**（`UNetSyncMovingFloorComponent`）を追加する。床が複数のコンポーネントで構成されるなら `Floor Root Reference` で床の基準コンポーネントを指定（既定はアクタのルート）。床が動くとき、その姿勢（位置・回転・スケール）が床空間になる。
2. **床の ID** は全クライアントで同じにする。
   - 自動（既定）: コンポーネントのパス名のハッシュ（PIE 接頭辞は除く）。同じレベルを読み込む UE クライアント同士なら一致する。レベルに置いたアクタだけで安定。
   - 手動: `Manual Floor Id` を ON にして非ゼロの値を入れる。**Unity の `NetSyncMovingFloor`（Manual Floor ID）と混在させる場合、ランタイムでスポーンする床、別レベルの同じ床には必須**。`int32` のため `0x80000000` 以上は負数で入力する（`0xFFFFFFFF` は `-1`）。
   - 実際の ID は `Floor Id`（詳細パネルの Info、BP では `Get Floor Id` / `Get Floor Id Hex`）で確認できる。`0xABCD1234` 形式は Unity のインスペクタ表示と同じ。重複した ID は 2 つ目の登録が拒否される（警告ログ）。
3. 床は **`TG_PostPhysics` までに**（`TG_PostPhysics` を含め、それより前の Tick グループで）動かす（既定の `TG_PrePhysics`、物理シミュレーション、Sequencer など）。`NetSync Moving Floor` コンポーネントは `TG_PostPhysics` で（床のアクタの後に）床の動きを読んでリグを運ぶ。エンジンはカメラを `TG_PostPhysics` の後、`TG_PostUpdateWork` の前に更新するので、それより遅く運ぶとリグが 1 フレーム遅れて描画される。マネージャーとアバターは `TG_PostUpdateWork` で運ばれたリグを読み、姿勢を送る。

### 乗る・降りる（Blueprint）

`NetSync Moving Floor` コンポーネント（床ごと）:

- `Board Local Avatar` → bool。自分を床に乗せる。以降、ローカルアバターは床ローカル座標で姿勢を送り、`Carry Local Rig While On Floor`（既定 ON）ならローカルの XR リグ（下記）が床の動きに運ばれる。乗車ゾーンの `On Component Begin Overlap` などから呼ぶ。
- `Leave Local Avatar`: 降りる（ワールド座標の送信に戻る）。
- `Is Local Avatar On Floor`、`Get Floor Id` / `Get Floor Id Hex`、`Is Floor Registered`、`Get Floor Root`、`Set Local Rig Root`。
- イベント: `On Local Avatar Boarded` / `On Local Avatar Left`（Unity のコンポーネントには無い UE 版の追加。マネージャーの API やルーム変更で乗降した場合も出る）。

`NetSync Manager`（Unity の `NetSyncManager` の同名 API）:

- `Register Moving Floor (FloorId, FloorComponent)` / `Unregister Moving Floor (FloorId)`
- `Board Local Avatar On Moving Floor (FloorId)`（登録済みの床にだけ乗れる。リグは運ばない）/ `Board Local Avatar On Moving Floor With Component (FloorId, FloorComponent)`（登録して乗る）/ `Leave Local Avatar From Moving Floor`
- `Get Local Moving Floor Id`、`Is Local Avatar On Moving Floor`、`Is Local Avatar On Moving Floor Id (FloorId)`
- `Get Moving Floor Id For Client (ClientNo)`、`Try Get Moving Floor For Client (ClientNo, WarnIfMissingId) → FloorTransform`（床の現在のワールド姿勢）

接続前に乗ってもよい（接続が始まった時点で乗り直し、`@system:movingFloor` は接続後に送られる）。再接続後は、床に乗っていればその変数を送り直す。ルーム変更（`Set Room Id`）では乗車が解除される。

### ローカルの XR リグを運ぶ

床に乗っている間、リグを床の**フレームごとの移動量**だけ動かす（Unity の `UpdateLocalXRRigRootPose`。リグの現在姿勢に床の差分を足すので、床の更新の合間のスナップターンや移動は保たれる）。

- 運ぶ対象（Unity の XR Origin のルート相当）は、`Local Rig Root Reference`（または `Set Local Rig Root`）で指定したコンポーネント。**空なら、ローカルアバターのアクタのルートコンポーネント**（リグ全体。Unity の `RigTransformResolver` が XR Origin のルートを運ぶのと同じ）。Tracking Origin だけを運んでも、その親（カプセルなど）が取り残されるため、既定はアクタのルートにしている。
- 運ぶ計算は UE のワールド（double、cm）で直接行う（床の `FTransform` の前フレームとの差分。回転の差で位置と向きを運び、スケールはリグに掛けない。コアの `MovingFloorCarryRig` と同じ意味）。ワイヤ用の Unity 空間（float）には変換しないので、原点から遠いワールドでもリグがガタつかない。
- **二重移動の防止**: ローカルの Pawn が `ACharacter` で、その `Character Movement Component` の移動ベース（`GetMovementBase`）がこの床のアクタのコンポーネントに属しているときは、リグを運ばない（キャラクタームーブメントのベース追従がすでに動かしている）。それ以外の Pawn を床の子にアタッチして運ぶ構成にしている場合は、二重に動かないよう `Carry Local Rig While On Floor` を OFF にする。
- 床自身にリグを子として付ける必要は無い。床を動かすコードは `TG_PostPhysics` までに動かすこと。

### 他クライアントの床上のアバター

床に乗った相手の頭・手・Virtual は、**このクライアントの**同じ ID の床の現在姿勢で投影される（床が動いた後に再投影するので、床に対して遅れない）。床の ID が未登録、または床が無い間は、頭・手・Virtual と手の表示/非表示を直前のまま保持し、警告ログを 1 回出す。`Physical Transform` は床の上でも更新される。`NetSync Object` は床とは無関係（ワールド座標で同期）。

## オフラインモード

Unity の `NetSyncManager` の `Offline Mode` の移植。サーバー無しで試すためのモード。

- `NetSync Manager` の **`Offline Mode`** を ON にする（開始時に読む。実行中の変更は無効）。Blueprint では `Is Offline Mode`。
- ディスカバリ・ソケット・ネットワークスレッドを一切作らない。最初の Tick で「接続」し、**clientNo は 1**、`On Ready` がすぐに発火する。
- **接続前に設定したものの順序は Unity と同じ**: 開始時にまず核の時計を進め、接続前に呼んだ変数・RPC・乗車を書き込んでから最初の Tick で「接続」する。接続前に設定したネットワーク変数の変更イベントは `On Ready` より**前**に発火する（所有権要求は Ready になってから処理する）。
- RPC は自分にだけ折り返す（全員宛て、または自分の clientNo を含む宛先。他の宛先は捨てる。`On RPC Received` の送信者は自分）。接続前に呼んだ RPC・変数・所有権要求も正しく流れる（Ready で処理）。
- ネットワーク変数はサーバーを介さずローカルに書き込まれ、`On Global Variable Changed` / `On Client Variable Changed` は設定した瞬間に同期で発火する（値が変わったときだけ）。
- ポーズは捨てられ、他のクライアントは存在しない。オブジェクトの所有権要求は効果が無い（未所有のまま）。`Set Room Id` は次の Tick で再「接続」する。
- 移動床も使える（乗降の変数はローカルに書かれる）。

## エディタからサーバーを起動

エディタモジュール（`StylyNetSyncEditor`）から、公式 Python サーバー（`styly-netsync-server`）を外部ターミナルで起動できる。Unity 版の `STYLY > STYLY NetSync > Start NetSync Server` の移植。

### uv の導入

サーバーは [uv](https://docs.astral.sh/uv/) の `uvx` 経由で起動するため、uv（0.9.2 以降）が必要。

- Windows: `winget install --id=astral-sh.uv -e`、または PowerShell で `powershell -ExecutionPolicy ByPass -c "irm https://astral.sh/uv/install.ps1 | iex"`
- macOS: `brew install uv`、または `curl -LsSf https://astral.sh/uv/install.sh | sh`
- Linux: `curl -LsSf https://astral.sh/uv/install.sh | sh`

uv が見つからないと、起動したターミナル内で導入方法を案内し、インストールするか（y/n）を尋ねる。**確認なしに自動インストールすることはない。** uv の版が古い場合も案内して終了する（`uv self update` で更新）。

### メニューの場所

レベルエディタのメニューバー `Tools > STYLY NetSync` に 2 つの項目がある。

- **Start Python Server...**: サーバー起動ウィンドウ（独立したタブ）を開く。
- **Add NetSync Manager to Level**: 開いているレベルに `NetSync Manager` を追加して選択する。レベルに既にあれば、追加せずに選択だけする（1 ワールドに 1 つ）。追加は元に戻す（Ctrl+Z）で取り消せる。

### 起動ウィンドウ

上のパネルが設定、下に実行するコマンドのプレビューがある。設定の項目:

| 項目 | 内容 | 既定 |
|---|---|---|
| Server Version | `styly-netsync-server@<版>` の版。このプラグインが対応する版 | `0.17.5` |
| Server Discovery Port | ディスカバリ用 UDP ポート。レベルに `NetSync Manager` があれば、ウィンドウを開いたときにその `Server Discovery Port` を採用する | `49999` |
| Advanced: Disable Server Discovery | ディスカバリを使わない（`--no-server-discovery`） | オフ |
| Advanced: Control / Transform / PUB / REST API Port | 各ポート | `5555` / `5557` / `5556` / `8800` |
| Advanced: Config File | サーバーの TOML 設定ファイル。ウィンドウの設定が優先される | なし |
| Advanced: Log Dir / Log Rotation / Log Retention / Console Log Level / JSON Console Output | ログ設定 | サーバー既定 |

既定値と異なる項目だけがコマンドに付く。既定値のときのコマンドは次のとおり。

```
uvx --exclude-newer "5 days" --exclude-newer-package "styly-netsync-server=2999-12-31" styly-netsync-server@0.17.5
```

- `Copy Command` でプレビューをクリップボードにコピーできる（手元のターミナルで実行したいとき用。プレビューの引用符は表示用の二重引用符）。
- `Start Server` で外部ターミナルが開き、サーバーが起動する。Windows は PowerShell（実行ポリシーを今回のセッションだけ Bypass にする旨の確認ダイアログが出る）、macOS は Terminal.app、Linux は gnome-terminal / konsole / xterm / x-terminal-emulator のいずれか。起動用のスクリプトは一時フォルダに残り、24 時間より古いものはエディタ起動時に削除される。macOS は AppleScript を一時ファイル（`.applescript`）に書き出して `osascript <ファイル>` で起動する（UE の Mac 版 `CreateProc` は引数内のエスケープした引用符を解釈しないため）。Linux のターミナルへはスクリプトのパスを二重引用符で渡す。`Config File` / `Log Dir` は、相対パスで保存されていてもプロジェクトのルートを基準に絶対パスへ変換してから渡す。サーバーを止めるときは、そのターミナルで Ctrl+C。
- 設定は「エディタの環境設定」の `Plugins > STYLY NetSync Server` にも出る。保存先はユーザーごとのプロジェクト設定（`Saved/Config/<Platform>/EditorPerProjectUserSettings.ini`）で、チームには共有されない。

### PIE との組み合わせ

1. `Start Python Server...` でサーバーを起動したままにする（ターミナルは開いたまま）。
2. レベルに `NetSync Manager` を置く（`Add NetSync Manager to Level`）。`Server Address` を空にすると LAN 上のサーバーを自動検出する。同じ PC で試すなら `127.0.0.1` を指定すると確実。
3. PIE を開始する（複数クライアントは「再生オプション > プレイヤー数」を 2 以上にする。上の「サーバー起動と PIE での確認」参照）。

ディスカバリのポートを変えた場合は、サーバー側（このウィンドウの `Server Discovery Port`）と `NetSync Manager` の `Server Discovery Port` を揃える。ウィンドウはレベルの値を引き継ぐので、先に `NetSync Manager` を設定してからウィンドウを開くと揃う。Windows ファイアウォールの確認が出たときは、LAN 内の他の機器から接続する場合だけ許可すればよい（同じ PC の PIE だけなら不要）。
