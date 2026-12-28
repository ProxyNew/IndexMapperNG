# Reading saves that have shared indexes

For authors of tools that read Skyrim's saves. A tool that does not know shared indexes shows one plugin,
`IndexMapperNG ... .esm`, where a save has several. This page says how to get the plugins' names.

Plugin files are not concerned: nothing in them is shared.

## Is an index shared?

In the save's list of full plugins, the entry of a shared index has a name of this form:

```
IndexMapperNG <map> <shared index> <claims> <check sum>.esm
IndexMapperNG E0DA6F43 0 1208 0123456789ABCDEF.esm
```

No such file exists, and it is no missing plugin. `<shared index>` counts from 0 and is decimal, as is `<claims>`. The entry's place in
the save's list is the index that FormIDs of the save have, as with every plugin.

## Which plugin has a record?

The map is in the save's SKSE file (`.skse`), in the part of the plugin with the id `IMNG` (the number 494D4E47h), in its only record, of the
same type. It is text, with a line feed after every line:

```
IndexMapperNG map 2 <map>
claim <shared index> <plugin>
<first> <size> [<raw>]
...
sum <check sum>
```

- `<map>` is the same as in the entry's name. Plugin names are in small letters.
- A line below a claim gives the numbers `<first>` to `<first> + <size> - 1` of the index to the plugin's records `<raw>` to
  `<raw> + <size> - 1`. All three are hexadecimal. Without `<raw>` the numbers are the same.
- A plugin can have several claims. The last one says which shared index it is on. Older ones are kept, so that their numbers are not given to
  another plugin.

For a FormID of the save: take the plugin at its first two digits. If that is the entry of a shared index, look in the claims with its
`<shared index>` for the line that has the last six digits. The claim's plugin is the record's, and `<raw>` leads to its number in the
plugin file. If no line has them, the FormID belongs to no plugin, and it is invalid.

There is one exception. A claim whose plugin name begins with `*`, such as `claim 5 *mymod.esp`, says that this plugin has the shared index for
itself. Every FormID there that no other line has is one of its records too, with the same number: a DLL can have made it while playing.
Maps of version 1.0.0 do not have these claims.

```python
def read_map(text):
    claims = []
    for line in text.splitlines()[1:-1]:
        if line.startswith('claim '):
            _, index, name = line.split(' ', 2)
            claims.append((int(index), name, []))
        else:
            first, size, *raw = (int(part, 16) for part in line.split())
            claims[-1][2].append((first, size, raw[0] if raw else first))
    return claims

def owner(claims, shared_index, form_id):
    number = form_id & 0xFFFFFF
    for index, name, runs in claims:
        for first, size, raw in runs:
            if index == shared_index and first <= number < first + size:
                return name, raw + number - first
    for index, name, runs in claims:
        if index == shared_index and name.startswith('*'):
            return name[1:], number
    return None  # invalid
```

A tool that writes saves must leave the entries and the `IMNG` part as they are. The game loads the save only with a map that has the same claims.
