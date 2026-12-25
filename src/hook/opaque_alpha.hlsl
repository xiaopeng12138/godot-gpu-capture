// Writes alpha 1 to every pixel; the blend state keeps the colours.
float4 vs(uint id : SV_VertexID) : SV_Position {
	return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}

float4 ps() : SV_Target {
	return 1;
}
