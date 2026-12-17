-- SPDX-License-Identifier: GPL-2.0-or-later
-- IGRP Wireshark Lua dissector, IPv4 protocol number 9.
-- Wire format follows Hedrick, "An Introduction to IGRP" (no IETF RFC):
-- 12-byte header (version/opcode nibbles, edition, AS, route counts,
-- checksum) followed by 14-byte route vectors grouped as interior,
-- system and exterior. Save into Wireshark's personal plugins directory
-- and restart Wireshark. Filter with "igrp_custom".
local igrp = Proto('igrp_custom', 'Interior Gateway Routing Protocol (IGRP)')
local opcodes = { [1]='Update', [2]='Request' }
local f = {
  ver=ProtoField.uint8('igrp_custom.version','Version',base.DEC,nil,0xf0),
  opcode=ProtoField.uint8('igrp_custom.opcode','Opcode',base.DEC,opcodes,0x0f),
  edition=ProtoField.uint8('igrp_custom.edition','Edition',base.DEC),
  asn=ProtoField.uint16('igrp_custom.asn','Autonomous System',base.DEC),
  ninterior=ProtoField.uint16('igrp_custom.ninterior','Interior Routes',base.DEC),
  nsystem=ProtoField.uint16('igrp_custom.nsystem','System Routes',base.DEC),
  nexterior=ProtoField.uint16('igrp_custom.nexterior','Exterior Routes',base.DEC),
  checksum=ProtoField.uint16('igrp_custom.checksum','Checksum',base.HEX),
  checksum_valid=ProtoField.bool('igrp_custom.checksum_valid','Checksum Valid'),
  route_type=ProtoField.string('igrp_custom.route_type','Route Type'),
  network=ProtoField.bytes('igrp_custom.network','Network Number (3 classful bytes)'),
  network_address=ProtoField.string('igrp_custom.network_address','Network Address (reconstructed)'),
  delay=ProtoField.uint24('igrp_custom.delay','Delay (tens of microseconds)',base.DEC),
  delay_us=ProtoField.uint32('igrp_custom.delay_us','Delay (microseconds)',base.DEC),
  unreachable=ProtoField.bool('igrp_custom.unreachable','Unreachable (delay 0xFFFFFF)'),
  bandwidth=ProtoField.uint24('igrp_custom.bandwidth','Bandwidth (scaled inverse, 10^7/kbps)',base.DEC),
  bandwidth_kbps=ProtoField.uint32('igrp_custom.bandwidth_kbps','Bandwidth (kbps)',base.DEC),
  mtu=ProtoField.uint16('igrp_custom.mtu','MTU',base.DEC),
  reliability=ProtoField.uint8('igrp_custom.reliability','Reliability (255 = 100%)',base.DEC),
  load=ProtoField.uint8('igrp_custom.load','Load (255 = 100%)',base.DEC),
  hop_count=ProtoField.uint8('igrp_custom.hop_count','Hop Count',base.DEC),
  trailing=ProtoField.bytes('igrp_custom.trailing','Trailing / Padding Bytes'),
  warning=ProtoField.string('igrp_custom.warning','Parse Note'),
}
igrp.fields = f
local malformed=ProtoExpert.new('igrp_custom.malformed','Malformed IGRP message',expert.group.MALFORMED,expert.severity.ERROR)
local bad_checksum=ProtoExpert.new('igrp_custom.bad_checksum','Bad IGRP checksum',expert.group.CHECKSUM,expert.severity.WARN)
igrp.experts={malformed,bad_checksum}
local function note(t,msg)
  t:add(f.warning,msg)
  t:add_proto_expert_info(malformed,msg)
end
local function valid_checksum(tvb)
  local sum, len = 0, tvb:len()
  for i=0,len-2,2 do sum=sum+tvb(i,2):uint() end
  if len%2==1 then sum=sum+tvb(len-1,1):uint()*256 end
  while sum>65535 do sum=sum%65536+math.floor(sum/65536) end
  return sum==65535
end
local function uint24(tvb,offset)
  return tvb(offset,1):uint()*65536+tvb(offset+1,1):uint()*256+tvb(offset+2,1):uint()
end
-- Interior vectors carry only the last three octets; the first octet comes
-- from the IP source address. System/exterior vectors carry the first
-- three octets and the last octet is zero.
local function reconstruct(kind,tvb,offset,pinfo)
  local a,b,c=tvb(offset,1):uint(),tvb(offset+1,1):uint(),tvb(offset+2,1):uint()
  if kind=='interior' then
    local first=tostring(pinfo.src):match('^(%d+)%.')
    if not first then return nil end
    return string.format('%s.%d.%d.%d',first,a,b,c)
  end
  return string.format('%d.%d.%d.0',a,b,c)
end
function igrp.dissector(tvb,pinfo,tree)
  local len=tvb:len()
  pinfo.cols.protocol='IGRP'
  local t=tree:add(igrp,tvb(), 'Interior Gateway Routing Protocol (IGRP)')
  if len < 12 then
    note(t,'Truncated: IGRP requires at least 12 bytes')
    if len > 0 then t:add(f.trailing,tvb()) end
    pinfo.cols.info='IGRP (truncated)'
    return len
  end
  local version=math.floor(tvb(0,1):uint()/16)
  local opcode=tvb(0,1):uint()%16
  t:add(f.ver,tvb(0,1)); t:add(f.opcode,tvb(0,1)); t:add(f.edition,tvb(1,1))
  t:add(f.asn,tvb(2,2))
  local counts={tvb(4,2):uint(),tvb(6,2):uint(),tvb(8,2):uint()}
  t:add(f.ninterior,tvb(4,2)); t:add(f.nsystem,tvb(6,2)); t:add(f.nexterior,tvb(8,2))
  t:add(f.checksum,tvb(10,2))
  if tvb:reported_len()>len then
    note(t,'Capture truncated: checksum not checked')
  else
    local valid=valid_checksum(tvb)
    t:add(f.checksum_valid,valid):set_generated()
    if not valid then t:add_proto_expert_info(bad_checksum) end
  end
  if version~=1 then t:add(f.warning,'Unsupported IGRP version (expected 1)') end
  local name=opcodes[opcode] or ('Unknown opcode '..opcode)
  if not opcodes[opcode] then t:add(f.warning,'Unknown IGRP opcode '..opcode) end
  local total=counts[1]+counts[2]+counts[3]
  if opcode==2 and total>0 then
    t:add(f.warning,'Request carries route entries (expected a bare header)')
  end
  pinfo.cols.info=string.format('%s, AS %u, %u interior, %u system, %u exterior',
    name,tvb(2,2):uint(),counts[1],counts[2],counts[3])
  local kinds={'interior','system','exterior'}
  local labels={'Interior','System','Exterior'}
  local off=12
  for section=1,3 do
    for i=1,counts[section] do
      if off+14>len then
        note(t,string.format('Truncated %s route %d: vector needs 14 bytes',labels[section],i))
        if off<len then t:add(f.trailing,tvb(off,len-off)) end
        return len
      end
      local kind=kinds[section]
      local address=reconstruct(kind,tvb,off,pinfo)
      local delay=uint24(tvb,off+3)
      local bandwidth=uint24(tvb,off+6)
      local unreachable=(delay==0xffffff)
      local summary=string.format('%s Route %d: %s',labels[section],i,address or '(unknown network)')
      if unreachable then
        summary=summary..', unreachable'
      else
        summary=summary..string.format(', delay %u us',delay*10)
        if bandwidth>0 then
          summary=summary..string.format(', bandwidth %u kbps',math.floor(10000000/bandwidth))
        end
      end
      local route=t:add(igrp,tvb(off,14),summary)
      route:add(f.route_type,tvb(off,14),kind):set_generated()
      local net_item=route:add(f.network,tvb(off,3))
      if address then
        net_item:append_text(' ('..address..')')
        route:add(f.network_address,tvb(off,3),address):set_generated()
      else
        note(route,'Cannot reconstruct interior network: no IPv4 source address')
      end
      local delay_item=route:add(f.delay,tvb(off+3,3))
      if unreachable then delay_item:append_text(' (unreachable)') end
      route:add(f.unreachable,tvb(off+3,3),unreachable):set_generated()
      if not unreachable then
        route:add(f.delay_us,tvb(off+3,3),delay*10):set_generated()
      end
      local bw_item=route:add(f.bandwidth,tvb(off+6,3))
      if bandwidth>0 then
        local kbps=math.floor(10000000/bandwidth)
        bw_item:append_text(string.format(' (%u kbps)',kbps))
        route:add(f.bandwidth_kbps,tvb(off+6,3),kbps):set_generated()
      else
        note(route,'Bandwidth field is zero (no kbps conversion)')
      end
      route:add(f.mtu,tvb(off+9,2))
      local reliability=tvb(off+11,1):uint()
      route:add(f.reliability,tvb(off+11,1)):append_text(string.format(' (%.0f%%)',reliability*100/255))
      local load=tvb(off+12,1):uint()
      route:add(f.load,tvb(off+12,1)):append_text(string.format(' (%.0f%%)',load*100/255))
      route:add(f.hop_count,tvb(off+13,1))
      off=off+14
    end
  end
  if off<len then t:add(f.trailing,tvb(off,len-off)):append_text(' (may include padding or unrecognized data)') end
  return len
end
-- IPv4 protocol 9 = IGRP (not a TCP/UDP port).
DissectorTable.get('ip.proto'):add(9,igrp)
