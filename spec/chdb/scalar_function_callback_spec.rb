# frozen_string_literal: true

require 'spec_helper'

# The binding's side of a call, without the engine: ChDB::ScalarFunction.call_like_chdb registers a
# function for one call, has its callback evaluate a hand-built Arrow batch from a helper thread
# inside a chDB call, as chDB does, and then destroys it as chDB destroys a dropped function.
#
# call_like_chdb exists only in a test build: compile with CHDB_RUBY_TEST_HOOKS=1, as CI does
# (CHDB_RUBY_TEST_HOOKS=1 bundle exec rake). Without the variable these specs are skipped; with it,
# an extension built without the hook fails them instead of passing silently.
test_hooks = ChDB::ScalarFunction.respond_to?(:call_like_chdb, true)
if ENV['CHDB_RUBY_TEST_HOOKS'] == '1' && !test_hooks
  raise 'CHDB_RUBY_TEST_HOOKS=1, but the extension was built without it: rebuild it (bundle exec rake clean compile)'
end

RSpec.describe ChDB::ScalarFunction, skip: (test_hooks ? false : 'needs a test build: CHDB_RUBY_TEST_HOOKS=1') do
  before { @live = described_class.send(:live_count) }

  # Every call releases the function it registered before it returns.
  after { expect(described_class.send(:live_count)).to eq(@live) }

  def call(function, columns, rows:, offset: 0, error_size: 4096)
    described_class.send(:call_like_chdb, function.send(:registration), columns, rows, offset, error_size)
  end

  # An Arrow column; each buffer is a String of its bytes, or nil.
  def column(format, *buffers, length:, null_count: 0, offset: 0)
    [format, length, null_count, offset, buffers]
  end

  # A validity or boolean bitmap from its bits, the first one lowest.
  def bitmap(bits)
    [bits].pack('b*')
  end

  # What a batch function of these parameter types gets for columns.
  def read(types, columns, rows:, offset: 0)
    seen = nil
    function = described_class.create(name: 'f', return_type: 'Int64', parameter_types: types, batch: true) do |*values|
      seen = values
      Array.new(rows, 0)
    end
    expect(call(function, columns, rows: rows, offset: offset)[:error]).to be_nil
    seen
  end

  def read_error(columns, rows:)
    function = described_class.create(name: 'f', return_type: 'Int64', parameter_types: Array.new(columns.size, 'Int64'),
                                      batch: true) { Array.new(rows, 0) }
    call(function, columns, rows: rows)[:error]
  end

  # The result array of a function of return_type whose batch returns values.
  def write(return_type, values)
    function = described_class.create(name: 'f', return_type: return_type, parameter_type: 'Int64', batch: true) { values }
    call(function, [column('l', nil, [0].pack('q') * values.size, length: values.size)], rows: values.size)
  end

  def validity(result)
    result[:buffers][0]&.unpack1('b*')&.slice(0, result[:length])
  end

  def strings(result)
    offsets = result[:buffers][1].unpack('l*')
    Array.new(result[:length]) { |i| result[:buffers][2].byteslice(offsets[i], offsets[i + 1] - offsets[i]) }
  end

  describe 'reading arguments' do
    it 'reads a column at the offsets of the batch and of the column, with its validity bitmap' do
      # Rows 6 to 9 of the buffers: the batch's offset 2 plus the column's 4. Rows 7 and 9, on
      # either side of the end of the bitmap's first byte, are NULL.
      values = column('l', bitmap('1111111010111111'), [*0..15].pack('q*'), length: 16, null_count: 2, offset: 4)
      expect(read(['Int64'], [values], rows: 4, offset: 2)).to eq([[6, nil, 8, nil]])
    end

    it 'reads the validity bitmap of a column only when it has NULLs, or may have' do
      bits = bitmap('0101')
      values = [1, 2, 3, 4].pack('q*')
      columns = [column('l', bits, values, length: 4, null_count: 0), column('l', bits, values, length: 4, null_count: -1)]
      expect(read(%w[Int64 Int64], columns, rows: 4)).to eq([[1, 2, 3, 4], [nil, 2, nil, 4]])
    end

    it 'reads a column of the Arrow null type as nil' do
      expect(read(['Nullable(Int64)'], [column('n', length: 3, null_count: 3)], rows: 3)).to eq([[nil, nil, nil]])
    end

    it 'reads booleans from their bitmap, a NULL whatever its bit' do
      bools = column('b', bitmap('111011'), bitmap('010110'), length: 6, null_count: 1, offset: 1)
      expect(read(['Bool'], [bools], rows: 5)).to eq([[true, false, nil, true, false]])
    end

    it 'reads every integer width exactly, at its limits' do
      widths = { 'c' => ['c*', 8, true], 'C' => ['C*', 8, false], 's' => ['s*', 16, true], 'S' => ['S*', 16, false],
                 'i' => ['l*', 32, true], 'I' => ['L*', 32, false], 'l' => ['q*', 64, true], 'L' => ['Q*', 64, false] }
      limits = widths.values.map { |_, bits, signed| signed ? [-2**(bits - 1), 2**(bits - 1) - 1] : [0, 2**bits - 1] }
      columns = widths.zip(limits).map { |(format, (directive, _)), pair| column(format, nil, pair.pack(directive), length: 2) }
      expect(read(Array.new(8, 'Int64'), columns, rows: 2)).to eq(limits)
    end

    it 'reads floats as Float' do
      floats = read(%w[Float32 Float64], [column('f', nil, [1.5, 0.1].pack('f*'), length: 2),
                                          column('g', nil, [-Float::INFINITY, Float::NAN].pack('d*'), length: 2)], rows: 2)
      expect(floats[0]).to eq([1.5, [0.1].pack('f').unpack1('f')])
      expect(floats[1][0]).to eq(-Float::INFINITY)
      expect(floats[1][1]).to be_nan
    end

    it 'reads UTF-8 strings as UTF-8 and binary ones as ASCII-8BIT, with 32- or 64-bit offsets' do
      # The UTF-8 column skips its first string, "skip", and its fourth is NULL.
      text = column('u', bitmap('1110'), [0, 4, 4, 10, 10].pack('l*'), 'skiphéllo', length: 4, null_count: 1, offset: 1)
      bytes = column('z', nil, [0, 2, 4, 4].pack('l*'), "\xFF\x00ab".b, length: 3)
      strings = read(%w[String String], [text, bytes], rows: 3)
      expect(strings).to eq([['', 'héllo', nil], ["\xFF\x00".b, 'ab'.b, ''.b]])
      expect(strings.map { |values| values[1].encoding }).to eq([Encoding::UTF_8, Encoding::ASCII_8BIT])

      large = read(%w[String String], [column('U', nil, [0, 2].pack('q*'), 'é', length: 1),
                                       column('Z', nil, [0, 1].pack('q*'), "\x80".b, length: 1)], rows: 1)
      expect(large).to eq([['é'], ["\x80".b]])
    end

    it 'reads dates as Date' do
      dates = read(['Date32'], [column('tdD', nil, [0, -25_566, 19_782, (2**31) - 1].pack('l*'), length: 4)], rows: 4)
      expect(dates).to eq([[Date.new(1970, 1, 1), Date.new(1900, 1, 2), Date.new(2024, 2, 29),
                            Date.new(1970, 1, 1) + (2**31) - 1]])
      expect(dates[0].map(&:class).uniq).to eq([Date])
    end

    it 'reads a timestamp as the UTC Time it names, whatever its unit and time zone' do
      columns = [
        column('tss:Asia/Shanghai', nil, [0, 1_704_067_200].pack('q*'), length: 2),
        column('tsm:UTC', nil, [1_704_067_200_123, -1].pack('q*'), length: 2),
        column('tsu:UTC', nil, [1_704_067_200_123_456, 0].pack('q*'), length: 2),
        column('tsn:America/New_York', nil, [1_704_067_200_123_456_789, -1].pack('q*'), length: 2)
      ]
      times = read(Array.new(4, 'DateTime64(9)'), columns, rows: 2)
      expect(times.flatten.map(&:utc?).uniq).to eq([true])
      # Before 1970 the fraction still counts forward, from the second before.
      expect(times.map { |values| values.map { |time| [time.to_i, time.nsec] } }).to eq(
        [[[0, 0], [1_704_067_200, 0]],
         [[1_704_067_200, 123_000_000], [-1, 999_000_000]],
         [[1_704_067_200, 123_456_000], [0, 0]],
         [[1_704_067_200, 123_456_789], [-1, 999_999_999]]]
      )
    end

    it 'fails a batch with a layout it cannot read, naming the argument' do
      number = column('l', nil, [1].pack('q'), length: 1)
      {
        column('w:16', nil, 'x' * 16, length: 1) => 'argument 2 arrives as Arrow format w:16, which chdb-ruby does not read',
        column('l', nil, [1].pack('q'), length: 0) => 'argument 2 arrives in an unexpected Arrow layout',
        column('l', nil, length: 1) => 'argument 2 lacks Arrow buffer 1',
        column('u', nil, [2, 1].pack('l*'), 'ab', length: 1) => 'argument 2 has malformed Arrow string offsets',
        column('u', nil, [0, 2].pack('l*'), nil, length: 1) => 'argument 2 has malformed Arrow string offsets'
      }.each do |unreadable, message|
        expect(read_error([number, unreadable], rows: 1)).to eq("ChDB::Exception: #{message}")
      end
    end
  end

  describe 'writing results' do
    it 'writes booleans to a bitmap, and nil to the validity bitmap of a Nullable result' do
      bools = write('Nullable(Bool)', [true, false, nil, true])
      expect(bools.values_at(:format, :length, :null_count, :offset, :nullable, :released))
        .to eq(['b', 4, 1, 0, true, true])
      expect(bools[:buffers][1].unpack1('b*')[0, 4]).to eq('1001')
      expect(validity(bools)).to eq('1101')
    end

    it 'leaves out the validity bitmap when no value is NULL' do
      expect(write('Nullable(Int64)', [1, 2]).values_at(:buffers, :null_count, :nullable))
        .to eq([[nil, [1, 2].pack('q*')], 0, true])
      expect(write('Int64', [1, 2]).values_at(:buffers, :nullable)).to eq([[nil, [1, 2].pack('q*')], false])
    end

    it 'writes signed integers as int64 and unsigned ones as uint64, for chDB to narrow' do
      expect(write('Int8', [-2**63, 2**63 - 1, 0]).values_at(:format, :buffers))
        .to eq(['l', [nil, [-2**63, 2**63 - 1, 0].pack('q*')]])
      expect(write('UInt16', [0, 2**64 - 1]).values_at(:format, :buffers)).to eq(['L', [nil, [0, 2**64 - 1].pack('Q*')]])
    end

    it 'fails a batch with an integer result that is not an Integer or does not fit in 64 bits' do
      {
        ['Int64', 2**63] => 'RangeError: the Int64 result must fit in a 64-bit signed integer, not 9223372036854775808',
        ['Int64', -2**63 - 1] =>
          'RangeError: the Int64 result must fit in a 64-bit signed integer, not -9223372036854775809',
        # Its 64 lowest bits are 0.
        ['Int64', -2**64] => 'RangeError: the Int64 result must fit in a 64-bit signed integer, not -18446744073709551616',
        ['UInt64', -1] => 'RangeError: the UInt64 result must fit in a 64-bit unsigned integer, not -1',
        ['UInt64', 2**64] =>
          'RangeError: the UInt64 result must fit in a 64-bit unsigned integer, not 18446744073709551616',
        ['Int32', 1.5] => 'TypeError: the Int32 result must be an Integer, not 1.5',
        ['UInt8', '1'] => 'TypeError: the UInt8 result must be an Integer, not "1"'
      }.each do |(type, value), message|
        expect(write(type, [value])[:error]).to eq(message)
      end
    end

    it 'writes floats as float64, from any Numeric' do
      expect(write('Float32', [1, 2.5, Rational(1, 4)]).values_at(:format, :buffers))
        .to eq(['g', [nil, [1.0, 2.5, 0.25].pack('d*')]])
      expect(write('Float64', ['1.5'])[:error]).to eq('TypeError: the Float64 result must be a Float or an Integer, not "1.5"')
    end

    it 'writes the bytes of a string, whatever its encoding' do
      values = ['héllo', "\xFF\x00".b, 'hi'.encode('UTF-16LE'), '']
      result = write('String', values)
      expect(result[:format]).to eq('z')
      expect(strings(result)).to eq(values.map(&:b))
      expect(write('String', [:symbol])[:error]).to eq('TypeError: the String result must be a String, not :symbol')
    end

    it 'writes dates as days since 1970' do
      dates = [Date.new(1970, 1, 1), Date.new(1900, 1, 2), DateTime.new(2024, 2, 29, 23, 0, 0, '+01:00')]
      expect(write('Date32', dates).values_at(:format, :buffers)).to eq(['tdD', [nil, [0, -25_566, 19_782].pack('l*')]])
      expect(write('Date', [Time.at(0)])[:error]).to start_with('TypeError: the Date result must be a Date, not ')
      expect(write('Date32', [Date.new(1970, 1, 1) + (2**31)])[:error])
        .to eq('RangeError: the Date32 result 5881580-07-12 is out of range')
    end

    it 'writes a Time as a UTC timestamp in the unit of the declared precision' do
      moment = Time.at(1_704_067_200, 123_456_789, :nsec, in: '+08:00')
      {
        'DateTime' => ['tss:UTC', 1_704_067_200],
        "DateTime('Asia/Shanghai')" => ['tss:UTC', 1_704_067_200],
        'DateTime64(2)' => ['tsm:UTC', 1_704_067_200_123],
        'DateTime64(3)' => ['tsm:UTC', 1_704_067_200_123],
        'DateTime64(6)' => ['tsu:UTC', 1_704_067_200_123_456],
        "DateTime64(9, 'UTC')" => ['tsn:UTC', 1_704_067_200_123_456_789]
      }.each do |type, (format, value)|
        expect(write(type, [moment]).values_at(:format, :buffers)).to eq([format, [nil, [value].pack('q')]])
      end
      expect(write('DateTime64(3)', [Time.at(-1, 500, :millisecond)])[:buffers][1].unpack1('q')).to eq(-500)
      expect(write('DateTime64(9)', [Time.utc(2300)])[:error])
        .to eq('RangeError: the DateTime64(9) result 2300-01-01 00:00:00 UTC is out of range')
      expect(write('DateTime', [Date.new(2024, 1, 1)])[:error])
        .to start_with('TypeError: the DateTime result must be a Time, not #<Date: 2024-01-01')
    end

    it 'writes nil as NULL for a Nullable return type, and fails a batch with nil otherwise' do
      result = write('LowCardinality(Nullable(String))', [nil, 'a'])
      expect(result.values_at(:null_count, :nullable)).to eq([1, true])
      expect(validity(result)).to eq('01')
      expect(result[:buffers][1].unpack('l*')).to eq([0, 0, 1])
      expect(write('String', [nil])[:error])
        .to eq('TypeError: the function returned nil, but its return type String is not Nullable')
    end
  end

  describe 'options' do
    it 'derives each flag chDB gets from its own option, and batch from none' do
      {
        {} => [0, [false, false, false, false]],
        { volatile: true } => [1, [true, false, false, false]],
        { null_handling: 1 } => [2, [false, true, false, false]],
        { binary_strings: 'yes' } => [4, [false, false, true, false]],
        { batch: :on } => [0, [false, false, false, true]],
        { volatile: true, null_handling: true, binary_strings: true, batch: true } => [7, [true, true, true, true]],
        { volatile: nil, null_handling: false, binary_strings: nil, batch: false } => [0, [false, false, false, false]]
      }.each do |options, (flags, predicates)|
        function = described_class.create(name: 'f', return_type: 'Int64', parameter_type: 'Int64', **options) { |x| x }
        expect([function.volatile?, function.special_handling?, function.binary_strings?, function.batch?]).to eq(predicates)
        expect(call(function, [column('l', nil, [7].pack('q'), length: 1)], rows: 1)[:flags]).to eq(flags)
      end
    end

    it 'calls a row function once per row, and a batch function once per batch' do
      rows = []
      batches = []
      types = %w[Int64 String]
      row = described_class.create(name: 'f', return_type: 'Int64', parameter_types: types) do |x, s|
        rows << [x, s]
        x
      end
      batch = described_class.create(name: 'f', return_type: 'Int64', parameter_types: types, batch: true) do |x, s|
        batches << [x, s]
        x
      end
      columns = [column('l', nil, [1, 2].pack('q*'), length: 2), column('u', nil, [0, 1, 2].pack('l*'), 'ab', length: 2)]
      call(row, columns, rows: 2)
      call(batch, columns, rows: 2)
      expect(rows).to eq([[1, 'a'], [2, 'b']])
      expect(batches).to eq([[[1, 2], %w[a b]]])
    end

    it 'calls a function without arguments once per row of its batch' do
      count = 0
      function = described_class.create(name: 'f', return_type: 'Int64') { count += 1 }
      expect(call(function, [], rows: 3)[:buffers][1].unpack('q*')).to eq([1, 2, 3])
    end
  end

  describe 'error messages' do
    def failure(error_size: 4096, &block)
      call(described_class.create(name: 'f', return_type: 'Int64', &block), [], rows: 1, error_size: error_size)[:error]
    end

    it 'reports the class and the message of an exception, byte for byte' do
      expect(failure { raise ArgumentError, 'bad' }).to eq('ArgumentError: bad')
      expect(failure { raise Encoding::CompatibilityError, 'mixed' }).to eq('Encoding::CompatibilityError: mixed')
      expect(failure { raise "caf\xE9".b }).to eq("RuntimeError: caf\xE9".b)
      # A NUL byte would end the C string chDB reads, so it becomes a space.
      expect(failure { raise 'hi'.encode('UTF-16LE') }).to eq('RuntimeError: h i ')
    end

    it 'cuts a message to the error buffer, before a UTF-8 sequence rather than inside it' do
      # "RuntimeError: aé" is 17 bytes, and the buffer holds a NUL after them.
      expect(failure(error_size: 18) { raise 'aé' }).to eq('RuntimeError: aé'.b)
      expect(failure(error_size: 17) { raise 'aé' }).to eq('RuntimeError: a')
      expect(failure(error_size: 16) { raise 'aé' }).to eq('RuntimeError: a')
      expect(failure(error_size: 15) { raise 'aé' }).to eq('RuntimeError: ')
      expect(failure(error_size: 1) { raise 'aé' }).to eq('')
    end

    it 'reports an exception whose message cannot be read, or is not a String' do
      unreadable = Class.new(StandardError) { def message = raise('no message') }
      expect(failure { raise unreadable }).to eq('the scalar function raised an exception whose message cannot be read')
      numeric = Class.new(StandardError) { def message = 42 }
      expect(failure { raise numeric }).to match(/\A#<Class:0x\h+>: 42\z/)
    end
  end

  describe 're-entrancy' do
    it 'refuses a chDB call from the thread evaluating the function, for the batch only' do
      inner = described_class.create(name: 'g', return_type: 'Int64') { 1 }
      drop = described_class.create(name: 'f', return_type: 'Int64') { ChDB::Connection.drop_scalar_function('g') }
      nested = described_class.create(name: 'f', return_type: 'Int64') { call(inner, [], rows: 1) }
      [drop, nested].each do |function|
        expect(call(function, [], rows: 1)[:error]).to eq('ChDB::Exception: chDB cannot be called from inside a scalar function')
      end
      expect(call(inner, [], rows: 1)[:error]).to be_nil
    end

    it 'lets another thread call chDB meanwhile, which evaluates the batches of its own call' do
      threads = []
      inner = described_class.create(name: 'g', return_type: 'Int64') do
        threads << Thread.current
        2
      end
      outer = described_class.create(name: 'f', return_type: 'Int64') do
        threads << Thread.current
        Thread.new { call(inner, [], rows: 1)[:buffers][1].unpack1('q') }.value + 1
      end
      expect(call(outer, [], rows: 1)[:buffers][1].unpack1('q')).to eq(3)
      expect(threads.size).to eq(2)
      expect(threads[0]).to equal(Thread.current)
      expect(threads[1]).not_to equal(Thread.current)
    end
  end

  describe 'release' do
    it 'keeps a function registered until chDB destroys it, and lets it go as the call that did returns' do
      live = nil
      function = described_class.create(name: 'f', return_type: 'String', parameter_type: 'String') do |s|
        live = described_class.send(:live_count)
        GC.start
        GC.compact if GC.respond_to?(:compact)
        s * 2
      end
      result = call(function, [column('u', nil, [0, 2].pack('l*'), 'ab', length: 1)], rows: 1)
      expect(strings(result)).to eq(['abab'.b])
      expect(live).to eq(@live + 1)
    end
  end
end
