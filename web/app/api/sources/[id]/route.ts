import { NextResponse } from "next/server";

const PORT = Number(process.env.LOGANA_ENGINE_PORT ?? 24445);
const BASE_URL = process.env.LOGANA_ENGINE_BASE_URL ?? `http://127.0.0.1:${PORT}`;

export async function DELETE(_req: Request, { params }: { params: Promise<{ id: string }> }) {
  const { id } = await params;
  try {
    const res = await fetch(`${BASE_URL}/sources/${encodeURIComponent(id)}`, {
      method: "DELETE",
      cache: "no-store",
    });
    const data = await res.json();
    return NextResponse.json(data, { status: res.status });
  } catch {
    return NextResponse.json({ error: "engine unavailable" }, { status: 502 });
  }
}
