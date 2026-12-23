# frozen_string_literal: true

require 'open3'
require 'rbconfig'
require 'spec_helper'
require 'timeout'
require 'yaml'

RSpec.describe ChDB::ScalarFunction do
  # One database for the group, since the engine is meant to start once per
  # process; held in a Hash so that an example can reopen it for the others.
  before(:all) { @shared = { db: ChDB::Database.new(':memory:') } }
  after(:all) { @shared[:db].close }

  def db
    @shared[:db]
  end

  def reopen
    @shared[:db] = ChDB::Database.new(':memory:')
  end

  before do
    @names = []
    @live_before = ChDB::ScalarFunction.send(:live_count)
  end

  # Registrations are process-wide, so every example drops its own.
  after do
    @names.each do |name|
      ChDB::Connection.drop_scalar_function(name)
    rescue ChDB::Exception
      nil
    end
    expect(ChDB::ScalarFunction.send(:live_count)).to eq(@live_before)
  end

  def register(name, **options, &block)
    db.register_scalar_function(name: name, **options, &block)
    @names << name
    name
  end

  # Query output is binary; the expectations are UTF-8.
  def csv(sql)
    db.query_with_format(sql, 'CSV').force_encoding(Encoding::UTF_8)
  end

  # Runs a Ruby script in a child process that has the extension loaded, and
  # returns its output; a child that hangs is killed and fails the example.
  def run_child(script, timeout: 120)
    lib = File.expand_path('../../lib', __dir__)
    Open3.popen2e(RbConfig.ruby, '-I', lib, '-e', script) do |stdin, out, wait|
      stdin.close
      output = Thread.new { out.read }
      unless wait.join(timeout)
        Process.kill(:KILL, wait.pid)
        raise "child ruby hung:\n#{output.value}"
      end
      expect(wait.value).to be_success, "child ruby failed (#{wait.value}):\n#{output.value}"
      output.value
    end
  end

  it 'runs against the pinned libchdb, which has the scalar function ABI' do
    pinned = YAML.load_file(File.expand_path('../../dependencies.yml', __dir__)).dig('chdb', 'version')
    expect(ChDB.library_version).to eq(pinned)
  end

  describe '.create' do
    it 'builds a function from keyword arguments' do
      sf = described_class.create(name: :add, return_type: 'Int64', parameter_types: %w[Int64 Int32],
                                  null_handling: true, volatile: true, binary_strings: true, batch: true) { |a, b| a }
      expect(sf.name).to eq('add')
      expect(sf.parameter_types).to eq(%w[Int64 Int32])
      expect(sf.return_type).to eq('Int64')
      expect([sf.special_handling?, sf.volatile?, sf.binary_strings?, sf.batch?]).to eq([true, true, true, true])

      sf = described_class.create(name: 'one', return_type: :Int64, parameter_type: 'Int64') { |x| x }
      expect(sf.parameter_types).to eq(['Int64'])
      expect([sf.special_handling?, sf.volatile?, sf.binary_strings?, sf.batch?]).to eq([false, false, false, false])
    end

    it 'checks its arguments' do
      expect { described_class.create(name: 'f', return_type: 'Int64') }.to raise_error(ArgumentError, /Block required/)
      expect do
        described_class.create(name: 'f', return_type: 'Int64', parameter_type: 'Int64', parameter_types: ['Int64']) { 1 }
      end.to raise_error(ArgumentError, /both parameter_type and parameter_types/)
      expect { described_class.create(name: 1, return_type: 'Int64') { 1 } }.to raise_error(TypeError)
    end

    it 'rejects types it cannot convert' do
      ['Array(Int64)', 'Decimal(10, 2)', 'UUID', 'NotAType', 'int64', '', 42, nil].each do |type|
        expect { described_class.create(name: 'f', return_type: type) { 1 } }
          .to raise_error(ChDB::InvalidArgumentException, /unsupported return type/)
        expect { described_class.new.add_parameter(type) }
          .to raise_error(ChDB::InvalidArgumentException, /unsupported parameter type/)
      end
    end

    it 'normalizes the names it is given, and explains the types it supports' do
      sf = described_class.new
      sf.name = :plus_one
      sf.add_parameter(:Int64).add_parameter(' Nullable(String) ')
      sf.return_type = :'LowCardinality(String)'
      expect([sf.name, sf.parameter_types, sf.return_type])
        .to eq(['plus_one', %w[Int64 Nullable(String)], 'LowCardinality(String)'])
      expect([sf.name, *sf.parameter_types, sf.return_type]).to all(be_frozen)
      expect { sf.name = nil }.to raise_error(TypeError, 'NilClass is not a String or Symbol')
      expect { sf.return_type = 'Array(Int64)' }.to raise_error(
        ChDB::InvalidArgumentException,
        'unsupported return type "Array(Int64)": use Bool, Int8 to Int64, UInt8 to UInt64, Float32, Float64, ' \
        'BFloat16, String, Date, Date32, DateTime and DateTime64, also in Nullable or LowCardinality'
      )
      expect { sf.set_function }.to raise_error(ArgumentError, 'block is required')
    end

    it 'registers a frozen copy, which later changes leave alone' do
      sf = described_class.create(name: 'f', return_type: 'Int64', parameter_type: 'Int64') { |x| x }
      copy = sf.send(:registration)
      sf.add_parameter('String').set_volatile
      expect(copy).to be_frozen
      expect(copy.parameter_types).to eq(['Int64']).and be_frozen
      expect([copy.volatile?, sf.frozen?, sf.parameter_types]).to eq([false, false, %w[Int64 String]])
    end

    it 'accepts the supported types, also in Nullable and LowCardinality' do
      %w[Bool Int8 Int16 Int32 Int64 UInt8 UInt16 UInt32 UInt64 Float32 Float64 BFloat16 String Date Date32
         DateTime DateTime64(3) Nullable(Int64) LowCardinality(String) LowCardinality(Nullable(String))].each do |type|
        expect { described_class.new.add_parameter(type).return_type = type }.not_to raise_error
      end
      ["DateTime('UTC')", "DateTime64(9, 'Asia/Shanghai')", ' Nullable( DateTime64( 6 ) ) '].each do |type|
        expect { described_class.new.return_type = type }.not_to raise_error
      end
    end
  end

  describe 'registration' do
    it 'registers a function built with setters, like DuckDB::ScalarFunction' do
      sf = described_class.new
      sf.name = 'rb_setters'
      expect(sf.add_parameter('Int64')).to equal(sf)
      sf.return_type = 'Int64'
      expect(sf.set_function { |x| x * 3 }).to equal(sf)
      expect(db.register_scalar_function(sf)).to equal(db)
      @names << 'rb_setters'

      # The registered function is a copy: changing sf does not change it.
      sf.set_function { |x| x * 4 }
      sf.add_parameter('Int64')
      expect(csv('SELECT rb_setters(2)')).to eq("6\n")
    end

    it 'checks what it is given' do
      sf = described_class.create(name: 'rb_checked', return_type: 'Int64') { 1 }
      expect { db.register_scalar_function(sf, name: 'x') }.to raise_error(ArgumentError, /keyword arguments/)
      expect { db.register_scalar_function(sf) { 1 } }.to raise_error(ArgumentError, /block/)
      expect { db.register_scalar_function(Object.new) }.to raise_error(TypeError, /not a ChDB::ScalarFunction/)

      expect { db.register_scalar_function(described_class.new) }.to raise_error(ChDB::InvalidArgumentException, /name/)
      incomplete = described_class.new.tap { |f| f.name = 'rb_incomplete' }
      expect { db.register_scalar_function(incomplete) }.to raise_error(ChDB::InvalidArgumentException, /return type/)
      incomplete.return_type = 'Int64'
      expect { db.register_scalar_function(incomplete) }.to raise_error(ChDB::InvalidArgumentException, /set_function/)
      expect do
        db.register_scalar_function(name: 'rb_batch_without_arguments', return_type: 'Int64', batch: true) { [1] }
      end.to raise_error(ChDB::InvalidArgumentException, /needs a parameter/)
    end

    it 'takes the keyword arguments of ChDB::ScalarFunction.create' do
      {
        -> { db.register_scalar_function(name: 'rb_kw', return_type: 'Int64', parameter_type: 'Int64', parameter_types: ['Int64']) { |x| x } } =>
          /both parameter_type and parameter_types/,
        -> { db.register_scalar_function(name: 'rb_kw', return_type: 'Int64', parameter: 'Int64') { |x| x } } =>
          /unknown keyword: :parameter/,
        -> { db.register_scalar_function(return_type: 'Int64') { 1 } } => /missing keyword: :name/,
        -> { db.register_scalar_function(name: 'rb_kw', return_type: 'Int64') } => /Block required/
      }.each do |registration, message|
        expect(&registration).to raise_error(ArgumentError, message)
      end

      register('rb_one', return_type: 'String', parameter_type: 'Int64', &:to_s)
      register('rb_two', return_type: 'String', parameter_types: %w[Int64 String]) { |x, s| "#{x}#{s}" }
      register('rb_none', return_type: 'String', parameter_types: []) { 'none' }
      expect(csv("SELECT rb_one(1), rb_two(2, 'b'), rb_none()")).to eq("\"1\",\"2b\",\"none\"\n")
      expect { csv('SELECT rb_one(1, 2)') }.to raise_error(ChDB::Exception, /NUMBER_OF_ARGUMENTS_DOESNT_MATCH/)
    end

    it 'fails for a name a built-in function or another function has' do
      %w[plus LOWER sum].each do |name|
        expect { db.register_scalar_function(name: name, return_type: 'Int64', parameter_type: 'Int64') { |x| x } }
          .to raise_error(ChDB::Exception, /with that name already exists\. \(FUNCTION_ALREADY_EXISTS\)/)
      end
      register('rb_taken', return_type: 'Int64') { 1 }
      expect { db.register_scalar_function(name: 'rb_taken', return_type: 'Int64') { 2 } }
        .to raise_error(ChDB::Exception, /already registered/)
      expect(csv('SELECT rb_taken()')).to eq("1\n")
    end

    it 'fails for a type the engine rejects' do
      expect do
        db.register_scalar_function(name: 'rb_bad_zone', return_type: "DateTime('Not/AZone')") { Time.now }
      end.to raise_error(ChDB::Exception, %r{Not/AZone})
    end

    it 'needs an open database' do
      db.close
      expect { db.register_scalar_function(name: 'rb_closed', return_type: 'Int64') { 1 } }
        .to raise_error(ChDB::InvalidArgumentException, /closed database/)
    ensure
      reopen
    end
  end

  describe 'row functions' do
    it 'computes one row at a time' do
      register('rb_plus_one', return_type: 'Int64', parameter_type: 'Int64') { |x| x + 1 }
      expect(csv('SELECT rb_plus_one(41)')).to eq("42\n")
      expect(csv('SELECT rb_plus_one(toInt64(number)) FROM numbers(3)')).to eq("1\n2\n3\n")
      expect(csv('SELECT toTypeName(rb_plus_one(1))')).to eq("\"Int64\"\n")
      expect(db.execute('SELECT rb_plus_one(toInt64(number)) AS x FROM numbers(2)')).to eq([['1'], ['2']])
    end

    it 'takes several arguments, converted to the declared types' do
      register('rb_describe', return_type: 'String', parameter_types: %w[Int64 Float64 String]) do |i, f, s|
        "#{i.class} #{i} #{f.class} #{f} #{s.encoding} #{s}"
      end
      # An Int32 converts to the declared Int64, an Int64 to Float64; a UInt64 does not fit an Int64.
      expect(csv("SELECT rb_describe(toInt32(-5), 2, 'héllo')")).to eq("\"Integer -5 Float 2.0 UTF-8 héllo\"\n")
      expect { csv("SELECT rb_describe(toUInt64(1), 1, 'x')") }
        .to raise_error(ChDB::Exception, /does not convert to the declared Int64/)
      expect { csv("SELECT rb_describe(1, 1, 'x', 4)") }.to raise_error(ChDB::Exception, /NUMBER_OF_ARGUMENTS_DOESNT_MATCH/)
    end

    it 'maps integers of every width, both ways' do
      {
        'Int8' => [-2**7, 2**7 - 1], 'Int16' => [-2**15, 2**15 - 1], 'Int32' => [-2**31, 2**31 - 1],
        'Int64' => [-2**63, 2**63 - 1], 'UInt8' => [0, 2**8 - 1], 'UInt16' => [0, 2**16 - 1],
        'UInt32' => [0, 2**32 - 1], 'UInt64' => [0, 2**64 - 1]
      }.each do |type, (min, max)|
        name = register("rb_same_#{type.downcase}", return_type: type, parameter_type: type) do |x|
          raise TypeError, x.inspect unless x.is_a?(Integer)

          x
        end
        expect(csv("SELECT #{name}(to#{type}('#{min}')), #{name}(to#{type}('#{max}')), toTypeName(#{name}(to#{type}(0)))"))
          .to eq("#{min},#{max},\"#{type}\"\n")
      end
    end

    it 'maps floats, bools, dates and times' do
      register('rb_float', return_type: 'Float64', parameter_type: 'Float32') { |x| x * 2 }
      register('rb_bfloat', return_type: 'BFloat16', parameter_type: 'BFloat16') { |x| x / 3 }
      register('rb_not', return_type: 'Bool', parameter_type: 'Bool') { |x| !x }
      register('rb_next_day', return_type: 'Date', parameter_type: 'Date') { |d| d + 1 }
      register('rb_date32', return_type: 'String', parameter_type: 'Date32') { |d| "#{d.class} #{d.iso8601}" }
      register('rb_later', return_type: 'DateTime', parameter_type: 'DateTime') { |t| t + 3600 }
      register('rb_time', return_type: 'String', parameter_type: "DateTime64(3, 'Asia/Shanghai')") do |t|
        "#{t.class} #{t.utc?} #{t.strftime('%F %T.%L')}"
      end
      register('rb_nanos', return_type: "DateTime64(9, 'UTC')", parameter_type: "DateTime64(9, 'UTC')") { |t| t + 1 }

      expect(csv('SELECT rb_float(toFloat32(1.25))')).to eq("2.5\n")
      expect(csv('SELECT rb_bfloat(toBFloat16(3)), toTypeName(rb_bfloat(toBFloat16(3)))')).to eq("1,\"BFloat16\"\n")
      expect(csv('SELECT rb_not(true), rb_not(false), toTypeName(rb_not(true))')).to eq("false,true,\"Bool\"\n")
      expect(csv("SELECT rb_next_day(toDate('2024-02-28')), rb_next_day(toDate('2024-02-29'))"))
        .to eq("\"2024-02-29\",\"2024-03-01\"\n")
      expect(csv("SELECT rb_date32(toDate32('1900-01-02'))")).to eq("\"Date 1900-01-02\"\n")
      expect(csv("SELECT toString(rb_later(toDateTime('2024-01-02 03:04:05', 'UTC')), 'UTC'), toTypeName(rb_later(now()))"))
        .to eq("\"2024-01-02 04:04:05\",\"DateTime\"\n")
      # Times are exact instants in UTC; the declared time zone only changes how chDB shows them.
      expect(csv("SELECT rb_time(toDateTime64('2024-01-02 11:04:05.678', 3, 'Asia/Shanghai'))"))
        .to eq("\"Time true 2024-01-02 03:04:05.678\"\n")
      expect(csv("SELECT rb_nanos(toDateTime64('1969-12-31 23:59:58.123456789', 9, 'UTC'))"))
        .to eq("\"1969-12-31 23:59:59.123456789\"\n")
    end

    it 'converts a result to the declared type' do
      register('rb_hundred', return_type: 'UInt8', parameter_type: 'Int64') { |x| x * 100 }
      register('rb_as_float', return_type: 'Float64', parameter_type: 'Int64') { |x| x }
      register('rb_in_shanghai', return_type: "DateTime('Asia/Shanghai')") { Time.utc(2024, 1, 1) }
      register('rb_in_millis', return_type: 'DateTime64(3)') { Time.at(1_704_067_200, 123_456, :usec) }
      expect(csv('SELECT rb_hundred(2), toTypeName(rb_hundred(2)), rb_as_float(3)')).to eq("200,\"UInt8\",3\n")
      expect { csv('SELECT rb_hundred(3)') }
        .to raise_error(ChDB::Exception, /while converting the result of Scalar function 'rb_hundred'/)
      expect(csv('SELECT rb_in_shanghai()')).to eq("\"2024-01-01 08:00:00\"\n")
      expect(csv("SELECT toTimeZone(rb_in_millis(), 'UTC')")).to eq("\"2024-01-01 00:00:00.123\"\n")
    end

    it 'fails a query with a result that does not fit its type' do
      register('rb_text', return_type: 'Int64') { 'text' }
      register('rb_fraction', return_type: 'Int64') { 1.5 }
      register('rb_huge', return_type: 'Int64') { 2**63 }
      register('rb_negative', return_type: 'UInt64') { -1 }
      register('rb_not_bool', return_type: 'Bool') { 1 }
      register('rb_not_date', return_type: 'Date') { Time.now }
      register('rb_not_time', return_type: 'DateTime') { Date.today }
      register('rb_not_float', return_type: 'Float64') { '1.5' }
      register('rb_not_string', return_type: 'String') { :symbol }
      {
        'rb_text' => /TypeError: the Int64 result must be an Integer, not "text"/,
        'rb_fraction' => /TypeError: the Int64 result must be an Integer, not 1.5/,
        'rb_huge' => /RangeError: the Int64 result must fit in a 64-bit signed integer, not 9223372036854775808/,
        'rb_negative' => /RangeError: the UInt64 result must fit in a 64-bit unsigned integer, not -1/,
        'rb_not_bool' => /the Bool result must be true or false, not 1/,
        'rb_not_date' => /the Date result must be a Date/,
        'rb_not_time' => /the DateTime result must be a Time/,
        'rb_not_float' => /the Float64 result must be a Float or an Integer/,
        'rb_not_string' => /the String result must be a String, not :symbol/
      }.each do |name, message|
        expect { csv("SELECT #{name}()") }.to raise_error(ChDB::Exception, message)
      end
      expect(csv("SELECT 'still works'")).to eq("\"still works\"\n")
    end

    it 'keeps 64-bit integers exact at their limits' do
      register('rb_int_limits', return_type: 'Int64', parameter_type: 'UInt8') { |i| [-2**63, 2**63 - 1, 0][i] }
      register('rb_uint_limit', return_type: 'UInt64') { 2**64 - 1 }
      register('rb_uint_over', return_type: 'UInt64') { 2**64 }
      register('rb_int_under', return_type: 'Int64') { -2**64 }
      expect(csv('SELECT rb_int_limits(number::UInt8) FROM numbers(3)'))
        .to eq("-9223372036854775808\n9223372036854775807\n0\n")
      expect(csv('SELECT rb_uint_limit()')).to eq("18446744073709551615\n")
      expect { csv('SELECT rb_uint_over()') }.to raise_error(ChDB::Exception, /RangeError/)
      expect { csv('SELECT rb_int_under()') }.to raise_error(ChDB::Exception, /RangeError/)
    end

    it 'passes strings as UTF-8, or as binary with binary_strings' do
      register('rb_encoding', return_type: 'String', parameter_type: 'String') { |s| "#{s.encoding}:#{s.bytesize}" }
      register('rb_bytes', return_type: 'String', parameter_type: 'String', binary_strings: true) do |s|
        "#{s.encoding}:#{s.unpack1('H*')}"
      end
      register('rb_echo', return_type: 'String', parameter_type: 'String', binary_strings: true) { |s| s }
      expect(csv("SELECT rb_encoding('héllo'), rb_encoding(toFixedString('ab', 2))")).to eq("\"UTF-8:6\",\"UTF-8:2\"\n")
      expect { csv("SELECT rb_encoding(unhex('FF'))") }.to raise_error(ChDB::Exception, /not valid UTF-8/)
      expect(csv("SELECT rb_bytes(unhex('FF00FE'))")).to eq("\"ASCII-8BIT:ff00fe\"\n")
      expect(csv("SELECT hex(rb_echo(unhex('FF00FE')))")).to eq("\"FF00FE\"\n")
    end

    it 'returns NULL for nil with a Nullable return type only' do
      register('rb_maybe', return_type: 'Nullable(Int64)', parameter_type: 'Int64') { |x| x.odd? ? x : nil }
      register('rb_never_nil', return_type: 'Int64', parameter_type: 'Int64') { nil }
      expect(csv('SELECT rb_maybe(toInt64(number)), toTypeName(rb_maybe(1)) FROM numbers(3)'))
        .to eq("\\N,\"Nullable(Int64)\"\n1,\"Nullable(Int64)\"\n\\N,\"Nullable(Int64)\"\n")
      expect { csv('SELECT rb_never_nil(1)') }.to raise_error(ChDB::Exception, /returned nil, but its return type Int64 is not Nullable/)
    end

    it 'skips NULL arguments by default, and passes them with null_handling' do
      seen = Queue.new
      register('rb_skip_nulls', return_type: 'Int64', parameter_type: 'Int64') do |x|
        seen << x
        x * 10
      end
      register('rb_is_null', return_type: 'Bool', parameter_type: 'Nullable(Int64)', null_handling: true, &:nil?)
      expect(csv('SELECT rb_skip_nulls(if(number % 2 = 0, NULL, toInt64(number))) FROM numbers(4)')).to eq("\\N\n10\n\\N\n30\n")
      expect(csv('SELECT toTypeName(rb_skip_nulls(toNullable(toInt64(1))))')).to eq("\"Nullable(Int64)\"\n")
      expect(Array.new(seen.size) { seen.pop }).not_to include(nil)

      expect(csv('SELECT rb_is_null(if(number = 1, NULL, toInt64(number))) FROM numbers(3)')).to eq("false\ntrue\nfalse\n")
      expect(csv('SELECT rb_is_null(NULL), toTypeName(rb_is_null(toNullable(toInt64(1))))')).to eq("true,\"Bool\"\n")
    end

    it 'evaluates a deterministic function without arguments once, a volatile one for every row' do
      counter = 0
      register('rb_next', return_type: 'Int64') { counter += 1 }
      register('rb_next_volatile', return_type: 'Int64', volatile: true) { counter += 1 }
      expect(csv('SELECT count(DISTINCT rb_next()), count(DISTINCT rb_next_volatile()) FROM numbers(5)')).to eq("1,5\n")
    end

    it 'turns an exception into a query error, and the database keeps working' do
      register('rb_fail_on_zero', return_type: 'Int64', parameter_type: 'Int64') do |x|
        raise ArgumentError, 'zero is not allowed' if x.zero?

        x
      end
      expect { csv('SELECT rb_fail_on_zero(toInt64(number)) FROM numbers(3)') }
        .to raise_error(ChDB::Exception, /Scalar function 'rb_fail_on_zero' failed on a batch of 3 rows: ArgumentError: zero is not allowed.*UDF_EXECUTION_FAILED/)
      # Short-circuit evaluation hands the function only the rows its branch takes.
      expect(csv('SELECT if(number > 0, rb_fail_on_zero(toInt64(number)), -1) FROM numbers(3)')).to eq("-1\n1\n2\n")
      expect(csv('SELECT 1')).to eq("1\n")
    end

    it 'runs a query on many engine threads' do
      batches = 0
      register('rb_plus_one_mt', return_type: 'Int64', parameter_type: 'Int64') do |x|
        x + 1
      end
      register('rb_count_batches', return_type: 'UInt64', parameter_type: 'Int64', batch: true) do |values|
        batches += 1
        Array.new(values.size, 1)
      end
      expect(csv('SELECT sum(rb_plus_one_mt(toInt64(number))) FROM numbers(2000000) SETTINGS max_threads = 8'))
        .to eq("2000001000000\n")
      expect(csv('SELECT sum(rb_count_batches(toInt64(number))) FROM numbers_mt(1000000) SETTINGS max_threads = 8, max_block_size = 8192'))
        .to eq("1000000\n")
      expect(batches).to be > 8
    end
  end

  describe 'batch functions' do
    it 'computes a batch at a time from an Array per argument' do
      calls = 0
      register('rb_add', return_type: 'Int64', parameter_types: %w[Int64 Int64], batch: true) do |a, b|
        calls += 1
        a.zip(b).map { |x, y| x + y }
      end
      expect(csv('SELECT rb_add(toInt64(number), 1) FROM numbers(3)')).to eq("1\n2\n3\n")
      expect(csv('SELECT sum(rb_add(toInt64(number), 1)) FROM numbers(200000)')).to eq("20000100000\n")
      expect(calls).to be >= 3
    end

    it 'fails a query when a batch does not return a value per row' do
      register('rb_short', return_type: 'Int64', parameter_type: 'Int64', batch: true) { |x| x.drop(1) }
      register('rb_not_array', return_type: 'Int64', parameter_type: 'Int64', batch: true) { |x| x.size }
      expect { csv('SELECT rb_short(toInt64(number)) FROM numbers(2)') }
        .to raise_error(ChDB::Exception, /the function returned 1 values for 2 rows/)
      expect { csv('SELECT rb_not_array(1)') }.to raise_error(ChDB::Exception, /must return an Array, not Integer/)
    end
  end

  describe '#drop_scalar_function' do
    it 'unregisters a function and releases it, and the name can be registered again' do
      live = ChDB::ScalarFunction.send(:live_count)
      db.register_scalar_function(name: 'rb_dropped', return_type: 'Int64') { 1 }
      expect(ChDB::ScalarFunction.send(:live_count)).to eq(live + 1)
      expect(csv('SELECT rb_dropped()')).to eq("1\n")

      expect(db.drop_scalar_function('rb_dropped')).to equal(db)
      expect(ChDB::ScalarFunction.send(:live_count)).to eq(live)
      expect { csv('SELECT rb_dropped()') }.to raise_error(ChDB::Exception, /UNKNOWN_FUNCTION/)
      expect { db.drop_scalar_function('rb_dropped') }.to raise_error(ChDB::Exception, /is not registered/)

      register('rb_dropped', return_type: 'Int64') { 2 }
      expect(csv('SELECT rb_dropped()')).to eq("2\n")
    end

    it 'releases a function dropped while a query uses it once that query is done' do
      live = ChDB::ScalarFunction.send(:live_count)
      register('rb_in_use', return_type: 'Int64', parameter_type: 'Int64') { |x| x }
      stream = db.send_query('SELECT rb_in_use(toInt64(number)) FROM numbers(1000000) SETTINGS max_threads = 1')
      expect(stream.next.rows_read).to be > 0
      db.drop_scalar_function('rb_in_use')
      # chDB destroys the function once nothing uses it: until then its block stays here.
      expect(ChDB::ScalarFunction.send(:live_count)).to eq(live + 1)
      register('rb_in_use', return_type: 'Int64') { 2 }
      expect(ChDB::ScalarFunction.send(:live_count)).to eq(live + 2)
      stream.cancel
      expect(ChDB::ScalarFunction.send(:live_count)).to eq(live + 1)
      expect(csv('SELECT rb_in_use()')).to eq("2\n")
    end

    it 'keeps functions registered for the whole process, across databases' do
      register('rb_process_wide', return_type: 'Int64') { 7 }
      db.close
      db = ChDB::Database.new(':memory:')
      begin
        expect(db.execute('SELECT rb_process_wide()')).to eq([['7']])
      ensure
        db.close
      end
      # Dropping needs no open database.
      expect(db.drop_scalar_function('rb_process_wide')).to equal(db)
      @names.delete('rb_process_wide')
    ensure
      reopen
    end
  end

  describe 'threads' do
    it 'works through every query entry point' do
      register('rb_double', return_type: 'Int64', parameter_type: 'Int64') { |x| x * 2 }
      expect(db.execute('SELECT rb_double(21) AS x')).to eq([['42']])
      expect(db.execute2('SELECT rb_double(?) AS x', 2)).to eq([['x'], ['4']])
      expect(db.query('SELECT rb_double(3)').to_a).to eq([['6']])
      expect(db.query_with_format('SELECT rb_double(4) AS x', 'TSVWithNames')).to eq("x\n8\n")
      expect(db.get_first_row('SELECT rb_double(5), rb_double(6)')).to eq(%w[10 12])
      expect(db.get_first_value('SELECT rb_double(7)')).to eq('14')
      expect(db.prepare('SELECT rb_double(?)').execute(8).to_a).to eq([['16']])

      total = 0
      chunks = 0
      db.send_query('SELECT rb_double(toInt64(number)) FROM numbers(300000)', 'CSV') do |chunk|
        chunks += 1
        total += chunk.buf.split("\n").sum(&:to_i)
      end
      expect(chunks).to be > 1
      expect(total).to eq(299_999 * 300_000)

      stream = db.send_query('SELECT rb_double(toInt64(number)) FROM numbers(1000000)')
      expect(stream.next.rows_read).to be > 0
      stream.cancel
      expect(stream.eof?).to be true
      expect(db.execute('SELECT rb_double(1)')).to eq([['2']])
    end

    it 'runs queries from several Ruby threads at once' do
      register('rb_square', return_type: 'Int64', parameter_type: 'Int64') { |x| x * x }
      threads = Array.new(4) do |i|
        Thread.new do
          db.execute("SELECT sum(rb_square(toInt64(number))) FROM numbers(#{(i + 1) * 50_000}) SETTINGS max_threads = 4")
        end
      end
      expected = Array.new(4) { |i| n = (i + 1) * 50_000; [[((n - 1) * n * (2 * n - 1) / 6).to_s]] }
      expect(threads.map(&:value)).to eq(expected)
    end

    it 'releases the GVL while chDB runs a query' do
      ticks = 0
      ticker = Thread.new { loop { ticks += 1 } }
      sleep 0.05
      before = ticks
      db.execute('SELECT sleep(0.5)')
      ticker.kill
      expect(ticks - before).to be > 1000
    end

    it 'refuses a query from inside a function instead of waiting for itself' do
      register('rb_reenter', return_type: 'Int64', parameter_type: 'Int64') do |x|
        db.execute('SELECT 1')
        x
      end
      register('rb_reenter_fiber', return_type: 'Int64', parameter_type: 'Int64') do |x|
        Fiber.new { db.execute('SELECT 1') }.resume
        x
      end
      expect { csv('SELECT rb_reenter(1)') }
        .to raise_error(ChDB::Exception, /ChDB::Exception: chDB cannot be called from inside a scalar function/)
      expect { csv('SELECT rb_reenter_fiber(1)') }
        .to raise_error(ChDB::Exception, /chDB cannot be called from inside a scalar function/)
      expect(csv('SELECT 1')).to eq("1\n")
    end

    it 'fails the query on an Interrupt or exit in a function and raises it afterwards' do
      register('rb_interrupted', return_type: 'Int64', parameter_type: 'Int64') { raise Interrupt }
      register('rb_exit', return_type: 'Int64', parameter_type: 'Int64') { exit 3 }
      expect { csv('SELECT rb_interrupted(toInt64(number)) FROM numbers(100000)') }.to raise_error(Interrupt)
      expect { csv('SELECT rb_exit(1)') }.to raise_error(SystemExit) { |e| expect(e.status).to eq(3) }
      expect(csv('SELECT 1')).to eq("1\n")
    end

    it 'stops a query that evaluates a slow function when a Timeout expires' do
      register('rb_slow', return_type: 'Int64', parameter_type: 'Int64') do |x|
        sleep 0.001
        x
      end
      started = Process.clock_gettime(Process::CLOCK_MONOTONIC)
      expect do
        Timeout.timeout(0.3) { csv('SELECT sum(rb_slow(toInt64(number))) FROM numbers(1000000) SETTINGS max_threads = 4') }
      end.to raise_error(Timeout::Error)
      expect(Process.clock_gettime(Process::CLOCK_MONOTONIC) - started).to be < 10
      expect(csv('SELECT 1')).to eq("1\n")
    end

    it 'lets throw leave a query' do
      register('rb_throw', return_type: 'Int64', parameter_type: 'Int64') { throw :done, :thrown }
      expect(catch(:done) { csv('SELECT rb_throw(toInt64(number)) FROM numbers(100000)') }).to eq(:thrown)
      expect(csv('SELECT 1')).to eq("1\n")
    end

    it 'survives a thread killed while its query evaluates a function' do
      output = run_child(<<~RUBY)
        require 'chdb'
        db = ChDB::Database.new(':memory:')
        started = Queue.new
        db.register_scalar_function(name: 'slow', return_type: 'Int64', parameter_type: 'Int64') do |x|
          started << true
          sleep 0.01
          x
        end
        worker = Thread.new { db.execute('SELECT sum(slow(toInt64(number))) FROM numbers(1000000) SETTINGS max_threads = 4') }
        started.pop
        worker.kill
        worker.join
        puts db.execute('SELECT slow(41) + 1').inspect
        db.close
      RUBY
      expect(output).to eq("[[\"42\"]]\n")
    end

    it 'evaluates the batches a stream computes between two fetches' do
      register('rb_stream_rows', return_type: 'Int64', parameter_type: 'Int64') { |x| x }
      total = 0
      stream = db.send_query('SELECT rb_stream_rows(toInt64(number)) FROM numbers(500000) SETTINGS max_threads = 1', 'CSV')
      while (chunk = stream.next)
        total += chunk.buf.split("\n").sum(&:to_i)
        # chDB computes ahead meanwhile, and that batch waits for the next fetch.
        sleep 0.05
      end
      expect(total).to eq(499_999 * 500_000 / 2)
    end

    it 'runs another query while a stream is open' do
      register('rb_echo_stream', return_type: 'Int64', parameter_type: 'Int64') { |x| x }
      stream = db.send_query('SELECT rb_echo_stream(toInt64(number)) FROM numbers(10000000) SETTINGS max_threads = 4')
      expect(stream.next.rows_read).to be > 0
      result = Thread.new { db.execute('SELECT sum(rb_echo_stream(toInt64(number))) FROM numbers(1000)') }.value
      expect(result).to eq([['499500']])
      stream.cancel
    end

    it 'exits while a stream still has batches of a function to evaluate' do
      output = run_child(<<~RUBY)
        require 'chdb'
        db = ChDB::Database.new(':memory:')
        db.register_scalar_function(name: 'echo', return_type: 'Int64', parameter_type: 'Int64') { |x| x }
        stream = db.send_query('SELECT echo(toInt64(number)) FROM numbers(10000000) SETTINGS max_threads = 1')
        stream.next
        sleep 0.5
        puts 'exiting'
      RUBY
      expect(output).to eq("exiting\n")
    end

    it 'stays correct when the GC moves or collects objects' do
      register('rb_gc', return_type: 'Nullable(String)',
                        parameter_types: ['String', 'Int64', 'Date', "DateTime64(3, 'UTC')", 'Nullable(Float64)'],
                        null_handling: true) do |s, i, d, t, f|
        f.nil? ? nil : "#{s}-#{i}-#{d.iso8601}-#{t.strftime('%T.%L')}-#{f}"
      end
      register('rb_gc_batch', return_type: 'String', parameter_type: 'String', binary_strings: true, batch: true) do |s|
        s.map(&:reverse)
      end
      sql = "SELECT rb_gc('a', toInt64(number), toDate('2024-01-01') + number,
                          toDateTime64('2024-01-01 00:00:00.5', 3, 'UTC'), if(number = 1, NULL, number / 2)),
                    rb_gc_batch(concat('ab', toString(number)))
             FROM numbers(3)"
      expected = "\"a-0-2024-01-01-00:00:00.500-0.0\",\"0ba\"\n\\N,\"1ba\"\n\"a-2-2024-01-03-00:00:00.500-1.0\",\"2ba\"\n"
      GC.compact if GC.respond_to?(:compact)
      expect(csv(sql)).to eq(expected)
      GC.stress = true
      begin
        expect(csv(sql)).to eq(expected)
      ensure
        GC.stress = false
      end
    end

    it 'waits for a query inside Thread.handle_interrupt' do
      register('rb_masked', return_type: 'Int64', parameter_type: 'Int64') { |x| x + 1 }
      result = Thread.handle_interrupt(Object => :never) { csv('SELECT rb_masked(1)') }
      expect(result).to eq("2\n")
    end
  end
end
