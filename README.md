# duckdb-web

An open-source web UI for DuckDB, built into DuckDB itself as an extension, with an
[MCP](https://modelcontextprotocol.io) endpoint. Changes made through MCP (new tables, notebook
cells, query results) show up in the browser immediately.

DuckDB に組み込める、ソースが完全に公開された Web UI です。DuckDB UI（`ui` 拡張）とは別実装で、
サーバ（C++）もフロントエンド（素の HTML/CSS/JavaScript）もこのリポジトリにすべて含まれます。
MCP サーバのエンドポイントを持ち、MCP 経由の変更は Web UI にそのまま反映されます。

## 特長

| 機能 | 内容 |
| --- | --- |
| ノートブック | 複数ノートブック、セルの追加・削除・並べ替え、名前変更。`~/.duckdb/extension_data/web/notebooks/*.json` に保存 |
| SQL エディタ | シンタックスハイライト、補完（`autocomplete` 拡張）、整形（`duckdb_format_sql`）、`Ctrl/Cmd+Enter` で実行、`Shift+Enter` で実行して次へ、`Ctrl+/` でコメント切替 |
| 実行 | ノートブックごとに 1 接続（`SET`/`USE`/一時テーブルがセル間で共有）、複数文のセル、進捗表示、キャンセル、すべて実行 |
| 結果 | 結果グリッド（スクロールで追加読込、列ソート、値のコピー）、行数・実行時間、CSV ダウンロード、TSV コピー |
| カラムエクスプローラ | 結果の各列のヒストグラム／頻出値、NULL 率、ユニーク数、最小・最大・平均 |
| データベースブラウザ | アタッチ済み DB → スキーマ → テーブル/ビュー → 列のツリー、絞り込み、テーブルサマリ（行数・`SUMMARIZE`・プレビュー）、ATTACH/DETACH |
| ファイル読込 | CSV / Parquet / JSON をドラッグ＆ドロップでテーブル化 |
| ライブ同期 | Server-Sent Events。MCP・他のタブ・CLI からのカタログ変更やノートブック変更が即時反映 |
| MCP | Streamable HTTP（`POST /mcp`）。SQL 実行、スキーマ参照、ノートブック操作のツール群 |
| その他 | ダーク/ライトテーマ、サイドバーのリサイズ、トークン認証（任意） |

## ビルド（DuckDB バイナリに静的リンク）

UI のファイルはビルド時に C++ のバイト配列としてバイナリに埋め込まれます。Node.js などの
JavaScript ツールチェーンは不要です。

### DuckDB のソースツリーから

```bash
# duckdb と duckdb-web を並べてチェックアウトしている場合
cd duckdb
make reldebug EXTENSION_CONFIGS=../duckdb-web/extension_config.cmake
```

または、DuckDB 側の設定ファイル（GitHub から取得）を使います。

```bash
cd duckdb
make release EXTENSION_CONFIGS=.github/config/extensions/web.cmake
# ローカルのチェックアウトを使う場合
DUCKDB_WEB_DIRECTORY=/path/to/duckdb-web make release EXTENSION_CONFIGS=.github/config/extensions/web.cmake
```

### このリポジトリから

```bash
make release DUCKDB_SRCDIR=../duckdb   # ../duckdb/build/release/duckdb ができます
```

`web` 拡張と、エディタ補完に使う `autocomplete` 拡張が静的リンクされます。ローダブル拡張
（`web.duckdb_extension`）も同時にビルドされます。

## 使い方

```bash
duckdb my.duckdb -webui            # サーバを起動してブラウザを開く
```

SQL からは次の関数で操作します。

```sql
CALL start_web_ui();          -- サーバを起動してブラウザを開く
CALL start_web_ui_server();   -- サーバだけ起動
CALL stop_web_ui_server();
FROM web_ui_is_started();
```

| 設定 | 既定値 | 説明 |
| --- | --- | --- |
| `web_ui_port` | `4214` | ポート（`0` で空きポート） |
| `web_ui_host` | `127.0.0.1` | 待ち受けアドレス。ループバック以外にするとネットワークに公開されます |
| `web_ui_data_dir` | `~/.duckdb/extension_data/web` | ノートブックとアップロードファイルの保存先 |
| `web_ui_token` | （空） | 設定すると UI と MCP にトークンが必要（`Authorization: Bearer <token>`、ブラウザは一度 `?token=<token>` で開く） |
| `web_ui_max_rows` | `100000` | セルごとに保持する結果の最大行数 |

環境変数 `DUCKDB_WEB_UI_NO_BROWSER=1` を設定すると `start_web_ui()` はブラウザを開きません。

## MCP

エンドポイントは `http://localhost:4214/mcp`（Streamable HTTP トランスポート、JSON 応答）です。

```bash
claude mcp add --transport http duckdb http://localhost:4214/mcp
```

```json
{ "mcpServers": { "duckdb": { "type": "http", "url": "http://localhost:4214/mcp" } } }
```

| ツール | 内容 |
| --- | --- |
| `query` | SQL を実行して結果を JSON で返す（DDL/DML の結果は UI のカタログに即反映） |
| `list_tables` / `describe_table` | DB・スキーマ・テーブル・列の一覧／テーブルの列・行数・統計・プレビュー |
| `list_notebooks` / `get_notebook` | ノートブックの一覧／セルと実行状態 |
| `create_notebook` / `rename_notebook` / `delete_notebook` / `open_notebook` | ノートブック操作（作成・open すると UI がそのノートブックに切り替わる） |
| `add_cell` / `update_cell` / `delete_cell` / `move_cell` | セル操作。`add_cell` は既定で実行まで行い、UI にセルと結果がその場で出る |
| `run_cell` / `run_notebook` / `get_cell_result` / `cancel_query` | 実行・結果のページング・キャンセル |

`notebook_id` を省略すると、ブラウザで開いているノートブックが対象になります。UI 右上の
「Follow MCP」をオンにしておくと、MCP が触ったノートブック・セルへ自動で移動します。

## アーキテクチャ

```
ブラウザ (web/*.html|css|js)
   │  REST: /api/...          SSE: /api/events（変更通知）
   ▼
WebServer (src/web_server.cpp, cpp-httplib)  ◄── MCP: POST /mcp (src/mcp.cpp)
   │
   ├─ NotebookStore   ノートブックの永続化 (src/notebook_store.cpp)
   ├─ EventBus        全クライアントへの変更通知
   ├─ 実行            ノートブックごとの Connection、結果の保持・ページング・列統計 (src/query_runner.cpp)
   └─ カタログ監視    カタログバージョンを監視し、変更を通知（CLI など他の接続の変更も検知）
```

UI からの操作も MCP からの操作も同じサーバ側の処理を通り、結果はすべて EventBus 経由で配信されます。
そのため、MCP・別タブ・UI 自身のどこから変更しても全ブラウザに同じ内容が表示されます。

### HTTP API

| メソッド | パス | 説明 |
| --- | --- | --- |
| GET | `/api/info` | バージョン・URL など |
| GET | `/api/events` | Server-Sent Events（`notebook`, `notebooks`, `cell_state`, `cell_progress`, `catalog_changed`, `focus`, `activity`） |
| GET | `/api/catalog` | DB/スキーマ/テーブル/列 |
| GET | `/api/table?database=&schema=&table=` | テーブルサマリ |
| GET/POST | `/api/notebooks` | 一覧／作成 |
| GET/PATCH/DELETE | `/api/notebooks/{id}` | 取得／名前変更／削除 |
| POST | `/api/notebooks/{id}/cells` | セル追加 |
| PATCH/DELETE | `/api/notebooks/{id}/cells/{cell}` | セル更新／削除 |
| POST | `/api/notebooks/{id}/cells/{cell}/move`, `/run` | 移動／実行 |
| POST | `/api/notebooks/{id}/cancel` | 実行中クエリのキャンセル |
| GET | `/api/notebooks/{id}/cells/{cell}/result?offset=&limit=` | 結果のページ |
| GET | `/api/notebooks/{id}/cells/{cell}/summary` | 列統計 |
| GET | `/api/notebooks/{id}/cells/{cell}/export?format=csv\|tsv` | エクスポート |
| POST | `/api/autocomplete`, `/api/format`, `/api/focus`, `/api/upload?filename=` | 補完・整形・表示中ノートブックの通知・ファイルアップロード |

## セキュリティ

- 既定ではループバック（`127.0.0.1`）でのみ待ち受けます。
- DNS リバインディング対策として、ループバックで待ち受けている間は `Host` / `Origin` がローカル以外の要求を拒否します。
- `web_ui_host` を変更して公開する場合は `web_ui_token` を設定してください。UI と MCP から任意の SQL を実行できます。

## テスト

```bash
make test        # SQL logic tests（test/sql）
make test_e2e    # サーバを起動して HTTP API・SSE・MCP を検証
# BUILD=release でリリースビルドを対象にします（既定は reldebug）
```

## ライセンス

DuckDB と同じ MIT License です（[LICENSE](LICENSE)）。
