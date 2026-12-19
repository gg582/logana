import { NextRequest, NextResponse } from "next/server";

const PORT = Number(process.env.LOGANA_ENGINE_PORT ?? 24445);
const BASE_URL = process.env.LOGANA_ENGINE_BASE_URL ?? `http://127.0.0.1:${PORT}`;

export async function POST(req: NextRequest, { params }: { params: Promise<{ id: string }> }) {
  const { id } = await params;
  try {
    const contentType = req.headers.get("content-type") ?? "text/plain";
    const body = await req.arrayBuffer();
    const res = await fetch(`${BASE_URL}/sources/${encodeURIComponent(id)}/send`, {
      method: "POST",
      headers: { "content-type": contentType },
      body,
      cache: "no-store",
    });
    const text = await res.text();
    let data: unknown;
    try {
      data = text ? JSON.parse(text) : {};
    } catch {
      data = { ok: res.ok, raw: text };
    }
    return NextResponse.json(data, { status: res.status });
  } catch {
    return NextResponse.json({ ok: false, error: "engine unavailable" }, { status: 502 });
  }
}
