#!/usr/bin/env python3
"""End-to-end test of the web UI server: HTTP API, live events (SSE) and the MCP endpoint.

Usage: python3 scripts/e2e_test.py path/to/duckdb
"""

import json
import os
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Client:
    def __init__(self, base):
        self.base = base

    def request(self, method, path, body=None, headers=None, raw=False):
        data = None
        hdrs = dict(headers or {})
        if body is not None:
            data = body if isinstance(body, bytes) else json.dumps(body).encode()
            hdrs.setdefault("Content-Type", "application/json")
        req = urllib.request.Request(self.base + path, data=data, method=method, headers=hdrs)
        try:
            with urllib.request.urlopen(req, timeout=30) as res:
                text = res.read().decode()
                return res.status, (text if raw else (json.loads(text) if text else None)), res.headers
        except urllib.error.HTTPError as e:
            text = e.read().decode()
            return e.code, (text if raw else (json.loads(text) if text else None)), e.headers

    def mcp(self, method, params=None, id=1):
        status, body, headers = self.request(
            "POST", "/mcp", {"jsonrpc": "2.0", "id": id, "method": method, "params": params or {}},
            headers={"Accept": "application/json, text/event-stream"})
        assert status == 200, (status, body)
        return body, headers

    def tool(self, tool_name, **arguments):
        body, _ = self.mcp("tools/call", {"name": tool_name, "arguments": arguments})
        result = body["result"]
        text = result["content"][0]["text"]
        try:
            parsed = json.loads(text)
        except json.JSONDecodeError:
            parsed = text
        return parsed, result["isError"]


class EventListener(threading.Thread):
    """Collects Server-Sent Events from /api/events."""

    def __init__(self, base):
        super().__init__(daemon=True)
        self.base = base
        self.events = queue.Queue()

    def run(self):
        with urllib.request.urlopen(self.base + "/api/events", timeout=60) as res:
            event_type, data = None, []
            for raw in res:
                line = raw.decode().rstrip("\n")
                if line.startswith("event: "):
                    event_type = line[7:]
                elif line.startswith("data: "):
                    data.append(line[6:])
                elif line == "" and event_type:
                    self.events.put((event_type, json.loads("\n".join(data))))
                    event_type, data = None, []

    def wait_for(self, predicate, timeout=15):
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                event = self.events.get(timeout=max(0.1, deadline - time.time()))
            except queue.Empty:
                break
            if predicate(*event):
                return event
        raise AssertionError("expected event did not arrive")


def check(condition, message):
    if not condition:
        raise AssertionError(message)
    print(f"  ok  {message}")


def main():
    duckdb = sys.argv[1] if len(sys.argv) > 1 else "duckdb"
    port = free_port()
    data_dir = tempfile.mkdtemp(prefix="duckdb-web-")
    env = dict(os.environ, DUCKDB_WEB_UI_NO_BROWSER="1")
    proc = subprocess.Popen(
        [duckdb, "-cmd", f"SET web_ui_port={port}; SET web_ui_data_dir='{data_dir}'; CALL start_web_ui_server();"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, text=True)
    base = f"http://127.0.0.1:{port}"
    client = Client(base)
    try:
        for _ in range(100):
            try:
                status, info, _ = client.request("GET", "/api/info")
                if status == 200:
                    break
            except OSError:
                time.sleep(0.1)
        else:
            raise AssertionError("server did not start: " + proc.stdout.read())
        print("HTTP API")
        check(info["mcp_endpoint"].endswith("/mcp"), "info reports the MCP endpoint")
        status, html, headers = client.request("GET", "/", raw=True)
        check(status == 200 and "<title>DuckDB Web</title>" in html, "index.html is served")
        status, _, _ = client.request("GET", "/assets/app.js", raw=True)
        check(status == 200, "app.js is served")
        status, _, _ = client.request("GET", "/", headers={"Host": "evil.example.com"}, raw=True)
        check(status == 403, "foreign Host headers are rejected (DNS rebinding)")
        status, _, _ = client.request("GET", "/api/info", headers={"Origin": "http://evil.example.com"})
        check(status == 403, "foreign origins are rejected")

        listener = EventListener(base)
        listener.start()
        listener.wait_for(lambda t, d: t == "hello")

        status, notebooks, _ = client.request("GET", "/api/notebooks")
        check(len(notebooks["notebooks"]) == 1, "a welcome notebook exists")
        status, created, _ = client.request("POST", "/api/notebooks", {"name": "E2E", "cells": ["SELECT 42 AS answer"]})
        nb = created["notebook"]
        check(nb["name"] == "E2E" and len(nb["cells"]) == 1, "notebooks can be created")
        cell = nb["cells"][0]["id"]
        client.request("POST", f"/api/notebooks/{nb['id']}/cells/{cell}/run")
        _, state = listener.wait_for(lambda t, d: t == "cell_state" and d["cell_id"] == cell and d["status"] == "success")
        check(state["row_count"] == 1, "running a cell publishes its state")
        status, page, _ = client.request("GET", f"/api/notebooks/{nb['id']}/cells/{cell}/result?offset=0&limit=10")
        check(page["rows"] == [["42"]] and page["columns"][0]["name"] == "answer", "result rows can be fetched")
        status, summary, _ = client.request("GET", f"/api/notebooks/{nb['id']}/cells/{cell}/summary")
        check(summary["columns"][0]["kind"] == "numeric", "column summaries are computed")
        status, csv, _ = client.request("GET", f"/api/notebooks/{nb['id']}/cells/{cell}/export?format=csv", raw=True)
        check(csv == "answer\n42\n", "results export as CSV")
        client.request("PATCH", f"/api/notebooks/{nb['id']}/cells/{cell}", {"sql": "SELECT error('boom')"})
        client.request("POST", f"/api/notebooks/{nb['id']}/cells/{cell}/run")
        _, state = listener.wait_for(lambda t, d: t == "cell_state" and d["cell_id"] == cell and d["status"] == "error")
        check("boom" in state["error"], "errors are reported")
        check(os.path.exists(os.path.join(data_dir, "notebooks", nb["id"] + ".json")), "notebooks are persisted")
        client.request("PATCH", f"/api/notebooks/{nb['id']}/cells/{cell}",
                       {"sql": "SELECT sum(a.range * b.range) FROM range(1000000) a, range(1000000) b"})
        client.request("POST", f"/api/notebooks/{nb['id']}/cells/{cell}/run")
        listener.wait_for(lambda t, d: t == "cell_state" and d["cell_id"] == cell and d["status"] == "running")
        time.sleep(0.5)
        status, cancel, _ = client.request("POST", f"/api/notebooks/{nb['id']}/cancel")
        check(cancel["cancelled"], "a running query can be cancelled")
        listener.wait_for(lambda t, d: t == "cell_state" and d["cell_id"] == cell and d["status"] == "cancelled")
        check(True, "the cancellation is published")

        status, upload, _ = client.request("POST", "/api/upload?filename=people.csv", b"name,age\nann,31\nbob,42\n",
                                           headers={"Content-Type": "application/octet-stream"})
        check(status == 200 and upload["path"].endswith("people.csv"), "files can be uploaded")

        print("MCP")
        body, headers = client.mcp("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                                  "clientInfo": {"name": "e2e", "version": "1"}})
        check(body["result"]["serverInfo"]["name"] == "duckdb-web", "initialize")
        check(headers.get("Mcp-Session-Id"), "a session id is issued")
        status, _, _ = client.request("POST", "/mcp", {"jsonrpc": "2.0", "method": "notifications/initialized"})
        check(status == 202, "notifications are accepted")
        body, _ = client.mcp("tools/list")
        names = {tool["name"] for tool in body["result"]["tools"]}
        check({"query", "list_tables", "add_cell", "run_cell", "create_notebook"} <= names, "tools/list")

        result, is_error = client.tool("query", sql=f"CREATE TABLE people AS FROM '{upload['path']}'; FROM people ORDER BY age")
        check(not is_error and result["row_count"] == 2, "query tool runs SQL")
        listener.wait_for(lambda t, d: t == "catalog_changed")
        check(True, "catalog changes made through MCP reach the UI")
        status, catalog, _ = client.request("GET", "/api/catalog")
        tables = [t["name"] for d in catalog["databases"] for s in d["schemas"] for t in s["tables"]]
        check("people" in tables, "the catalog lists the new table")
        result, is_error = client.tool("query", sql="SELECT * FROM missing_table")
        check(is_error and "missing_table" in result["error"], "query errors are reported to the model")

        result, is_error = client.tool("add_cell", notebook_id=nb["id"], sql="SELECT count(*) AS n FROM people")
        check(not is_error and result["result"]["rows"] == [["2"]], "add_cell runs the new cell")
        _, event = listener.wait_for(lambda t, d: t == "notebook" and d["origin"] == "mcp")
        check(any(c["id"] == result["cell_id"] for c in event["notebook"]["cells"]), "the UI receives the new cell")
        listener.wait_for(lambda t, d: t == "cell_state" and d["cell_id"] == result["cell_id"] and d["source"] == "mcp")
        check(True, "the UI receives the cell result")
        updated, _ = client.tool("update_cell", notebook_id=nb["id"], cell_id=result["cell_id"],
                                 sql="SELECT max(age) AS oldest FROM people", run=True)
        check(updated["result"]["rows"] == [["42"]], "update_cell")
        state, _ = client.tool("get_notebook", notebook_id=nb["id"])
        check(len(state["cells"]) == 2, "get_notebook")
        described, _ = client.tool("describe_table", table="people", summarize=True)
        check(described["row_count"] == 2, "describe_table")
        created, _ = client.tool("create_notebook", name="From MCP", cells=["SELECT 1"], run=True)
        listener.wait_for(lambda t, d: t == "focus" and d["notebook_id"] == created["id"])
        check(created["cells"][0]["status"] == "success", "create_notebook opens and runs the notebook")
        body, _ = client.mcp("tools/call", {"name": "nope", "arguments": {}})
        check("error" in body, "unknown tools are rejected")
        print("all checks passed")
    finally:
        proc.stdin.close()
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    main()
