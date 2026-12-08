using Godot;
using GodotPlayFab.Internal;

namespace GodotPlayFab.Types;

public sealed class PlayFabMatchDetails : PlayFabObject
{
    internal PlayFabMatchDetails(GodotObject o) : base(o)
    {
    }

    public static PlayFabMatchDetails From(GodotObject o) => o == null ? null : new PlayFabMatchDetails(o);

    public const int PROTOCOLTCP = 0;

    public const int PROTOCOLUDP = 1;

    public string MatchId => GetString("match_id");

    public string ArrangedLobbyConnectionString => GetString("arranged_lobby_connection_string");

    public Godot.Collections.Array Members => GetArray("members");

    public string[] RegionPreferences => Get("region_preferences").AsStringArray();

    public Godot.Collections.Dictionary ServerDetails => GetDict("server_details");

    public bool HasServerDetails() => Call("has_server_details").AsBool();
}
