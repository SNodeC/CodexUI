# SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
# Maintainer projection. The build embeds its output, never a path into another product.
."$defs" as $d |
def modes($role):
    $d[$role] as $r |
    [$r.properties.transport.enum[] as $transport |
     $r.oneOf[] as $branch |
     ($branch["$ref"] // "" | split("/") | last) as $ref |
     ($branch.properties // {}) as $p |
     select(($p.transport.const // $d[$ref].properties.transport.const) == $transport) |
     {transport:$transport} +
     (if $ref == "ipEndpoint" then
         $d.ipEndpoint.properties.family.enum[] as $family |
         {family:$family, host:(if $family == "ipv6" then "::1" else "127.0.0.1" end),
          security:($p.security.const // $d.security.enum[]), port:$p.port.default} +
         (if $p.endpoint then {endpoint:$p.endpoint.default} else {} end)
      elif $ref == "rfcommEndpoint" then {security:$d.security.enum[],host:"",channel:null}
      elif $ref == "unixEndpoint" then {path:""}
      else {} end)];
{bridge:modes("bridge"), "app-server":modes("appServer"),
 family:$d.ipEndpoint.properties.family.default,security:$d.security.default,
 bridgeTransport:$d.bridge.properties.transport.default, providerTransport:$d.appServer.properties.transport.default,
 bridgeCommand:$d.bridge.properties.command.default, appCommand:$d.appServer.properties.command.default,
 probeCommand:$d.controller.properties.command.default, port:$d.port, channel:$d.rfcommEndpoint.properties.channel}
