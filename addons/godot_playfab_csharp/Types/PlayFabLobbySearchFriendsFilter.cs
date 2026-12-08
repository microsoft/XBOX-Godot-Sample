using Godot;
using GodotPlayFab.Internal;

namespace GodotPlayFab.Types;

public sealed class PlayFabLobbySearchFriendsFilter : PlayFabObject
{
    internal PlayFabLobbySearchFriendsFilter(GodotObject o) : base(o)
    {
    }

    public static PlayFabLobbySearchFriendsFilter From(GodotObject o) => o == null ? null : new PlayFabLobbySearchFriendsFilter(o);

    public bool IncludeSteamFriends => GetBool("include_steam_friends");

    public bool IncludeFacebookFriends => GetBool("include_facebook_friends");

    public string XboxFriendsToken => GetString("xbox_friends_token");
}