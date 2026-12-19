import { NextRequest, NextResponse } from "next/server";

const PORT = Number(process.env.LOGANA_ENGINE_PORT ?? 24445);
const BASE_URL = process.env.LOGANA_ENGINE_BASE_URL ?? `http://127.0.0.1:${PORT}`;

export async function GET(req: NextRequest) {
  const qs = req.nextUrl.searchParams.toString();
  const target = `${BASE_URL}/stream/history${qs ? `?${qs}` : ""}`;
  try {
    const res = await fetch(target, { cache: "no-store" });
    const data = await res.json();
    return NextResponse.json(data, { status: res.status });
  } catch {
    return NextResponse.json({ enabled: false, series: {}, count: 0 }, { status: 200 });
  }
}
